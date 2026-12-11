#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayScoreboardTracker.h"
#include "playback/packet/PacketLifecycle.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "playback/core/format/ByteBuffer.h"
#include "testing/test_framework.h"

namespace playback::core::protocol {
namespace {

using playback::core::format::ByteBuffer;
using playback::packet::describePacketLifecycle;
using playback::packet::PacketLifecycle;
using playback::packet::packetLifecycleName;

constexpr std::array<uint8_t, 16> kAliceUuid{
    0x10,
    0x11,
    0x12,
    0x13,
    0x14,
    0x15,
    0x46,
    0x17,
    0x88,
    0x19,
    0x1a,
    0x1b,
    0x1c,
    0x1d,
    0x1e,
    0x1f,
};

struct SyntheticSubChunkPacket {
    std::string packetBytes;
    std::string expectedTail0;
    std::string expectedTail1;
};

[[nodiscard]] SyntheticSubChunkPacket buildSyntheticSubChunkPacket() {
    ByteBuffer subPkt;
    subPkt.writeByte(0u);
    subPkt.writeVarInt(0);
    subPkt.writeUnsignedInt(static_cast<uint32_t>(int32_t{-33}));
    subPkt.writeUnsignedInt(static_cast<uint32_t>(int32_t{4}));
    subPkt.writeUnsignedInt(static_cast<uint32_t>(int32_t{-8}));
    subPkt.writeUnsignedVarInt(2u);

    // Entry 0: (dx=1, dy=-1, dz=2) with serialized data + 16-row heightMap + blobId.
    subPkt.writeByte(static_cast<uint8_t>(int8_t{1}));
    subPkt.writeByte(static_cast<uint8_t>(int8_t{-1}));
    subPkt.writeByte(static_cast<uint8_t>(int8_t{2}));
    std::size_t const tail0Start = static_cast<std::size_t>(subPkt.getWritePointer());
    subPkt.writeByte(1u);
    subPkt.writeByte(1u);
    subPkt.writeString(std::string_view("\x09\x01\x02\x03\x04", 5));
    subPkt.writeByte(1u);
    subPkt.writeByte(1u);
    for (int row = 0; row < 16; ++row) {
        subPkt.writeString(std::string_view("\x10\x20", 2));
    }
    subPkt.writeByte(0u);
    subPkt.writeByte(0u);
    subPkt.writeByte(1u);
    subPkt.writeUnsignedInt64(0x1122334455667788ull);
    std::size_t const tail0End = static_cast<std::size_t>(subPkt.getWritePointer());

    // Entry 1: (dx=0, dy=4, dz=-3) with serialized data only.
    subPkt.writeByte(static_cast<uint8_t>(int8_t{0}));
    subPkt.writeByte(static_cast<uint8_t>(int8_t{4}));
    subPkt.writeByte(static_cast<uint8_t>(int8_t{-3}));
    std::size_t const tail1Start = static_cast<std::size_t>(subPkt.getWritePointer());
    subPkt.writeByte(1u);
    subPkt.writeByte(1u);
    subPkt.writeString(std::string_view("\xaa\xbb\xcc", 3));
    subPkt.writeByte(0u);
    subPkt.writeByte(0u);
    subPkt.writeByte(0u);
    subPkt.writeByte(0u);
    subPkt.writeByte(0u);
    std::size_t const tail1End = static_cast<std::size_t>(subPkt.getWritePointer());

    SyntheticSubChunkPacket out;
    out.expectedTail0 = std::string(subPkt.view().substr(tail0Start, tail0End - tail0Start));
    out.expectedTail1 = std::string(subPkt.view().substr(tail1Start, tail1End - tail1Start));
    out.packetBytes   = std::move(subPkt.mBuffer);
    return out;
}

// --- PacketLifecycle tests ---

TEST(PacketLifecycleTest, ClassifiesPacketLifecyclesAndEnumBounds) {
    auto const rpi = describePacketLifecycle(PacketIds::ResourcePacksInfo);
    EXPECT_EQ(rpi.lifecycle, PacketLifecycle::PreWorldHandshake);
    EXPECT_TRUE(rpi.startsConfigurationEpoch);
    EXPECT_TRUE(rpi.isConfiguration());
    EXPECT_FALSE(rpi.keepsSequence());

    auto const sg = describePacketLifecycle(PacketIds::StartGame);
    EXPECT_EQ(sg.lifecycle, PacketLifecycle::PreWorldHandshake);
    EXPECT_FALSE(sg.startsConfigurationEpoch);
    EXPECT_TRUE(sg.isConfiguration());

    auto const cmds = describePacketLifecycle(PacketIds::AvailableCommands);
    EXPECT_EQ(cmds.lifecycle, PacketLifecycle::SnapshotLatest);
    EXPECT_TRUE(cmds.shouldReplayEverySnapshot());
    ASSERT_TRUE(cmds.supersedes.has_value());
    EXPECT_EQ(*cmds.supersedes, PacketIds::UpdateSoftEnum);

    auto const itemReg = describePacketLifecycle(PacketIds::ItemRegistryPacket);
    EXPECT_EQ(itemReg.lifecycle, PacketLifecycle::SnapshotLatest);
    EXPECT_TRUE(itemReg.isConfiguration());
    EXPECT_FALSE(itemReg.keepsSequence());
    EXPECT_FALSE(itemReg.supersedes.has_value());

    auto const trim = describePacketLifecycle(PacketIds::TrimData);
    EXPECT_EQ(trim.lifecycle, PacketLifecycle::SnapshotLatest);
    EXPECT_TRUE(trim.isConfiguration());

    auto const craft = describePacketLifecycle(PacketIds::CraftingData);
    EXPECT_EQ(craft.lifecycle, PacketLifecycle::SnapshotSequence);
    EXPECT_TRUE(craft.keepsSequence());
    EXPECT_TRUE(craft.shouldReplayEverySnapshot());
    EXPECT_TRUE(craft.isConfiguration());

    auto const fullChunk = describePacketLifecycle(PacketIds::FullChunkData);
    EXPECT_EQ(fullChunk.lifecycle, PacketLifecycle::Timeline);
    EXPECT_FALSE(fullChunk.isConfiguration());

    auto const movePlayer = describePacketLifecycle(PacketIds::MovePlayer);
    EXPECT_EQ(movePlayer.lifecycle, PacketLifecycle::Ignore);
    EXPECT_FALSE(movePlayer.isConfiguration());

    enum class MockPacketEnum : int {
        StartGame  = PacketIds::StartGame,
        Negative   = -1,
        OutOfRange = 70000,
    };
    EXPECT_EQ(describePacketLifecycle(MockPacketEnum::StartGame).lifecycle, PacketLifecycle::PreWorldHandshake);
    EXPECT_EQ(describePacketLifecycle(MockPacketEnum::Negative).lifecycle, PacketLifecycle::Timeline);
    EXPECT_EQ(describePacketLifecycle(MockPacketEnum::OutOfRange).lifecycle, PacketLifecycle::Timeline);

    EXPECT_EQ(packetLifecycleName(PacketLifecycle::Ignore), "Ignore");
    EXPECT_EQ(packetLifecycleName(PacketLifecycle::PreWorldHandshake), "PreWorldHandshake");
    EXPECT_EQ(packetLifecycleName(PacketLifecycle::SnapshotLatest), "SnapshotLatest");
    EXPECT_EQ(packetLifecycleName(PacketLifecycle::SnapshotSequence), "SnapshotSequence");
    EXPECT_EQ(packetLifecycleName(PacketLifecycle::Timeline), "Timeline");
}

TEST(PacketLifecycleTest, EvaluatesReplayDropPolicies) {
    ReplayPacketIsolationContext context;
    context.replayActive                = true;
    context.worldJoined                 = true;
    context.filterMovementPackets       = true;
    context.dropLocalServerWorldPackets = true;

    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SubChunkPacket), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::GameRulesChanged), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::StartGame), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::UpdateBlock), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::ItemRegistryPacket), ReplayPacketIsolation::Forward);

    context.dimensionTransitionPending = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Forward);

    EXPECT_TRUE(shouldDropClientToServerPacketDuringReplay(PacketIds::SubChunkRequestPacket));
    EXPECT_FALSE(shouldDropClientToServerPacketDuringReplay(PacketIds::FullChunkData));
}

// --- ReplayIdentityConstants tests ---

TEST(ReplayIdentityTest, FormatsUuidAndEvaluatesVersionWildcards) {
    EXPECT_EQ(kRecordedPlayerRuntimeId, (uint64_t{1} << 62));
    EXPECT_EQ(kRecordedPlayerUniqueId, std::numeric_limits<int64_t>::max() - 1024);

    auto const uuidStr = formatUuidString(kSyntheticRecordedPlayerUuid);
    EXPECT_EQ(uuidStr.size(), 36u);
    EXPECT_EQ(uuidStr, "50425245-4350-4c59-9245-5245434f5244");

    EXPECT_TRUE(isGameVersionAtLeast("26.6x", 60));
    EXPECT_FALSE(isGameVersionAtLeast("26.5x", 60));
    EXPECT_TRUE(isGameVersionAtLeast("26.4x", 40));
    EXPECT_FALSE(isGameVersionAtLeast("26.2x", 40));
    EXPECT_TRUE(isGameVersionAtLeast("1.26.6x", 60));
    EXPECT_FALSE(isGameVersionAtLeast("1.26.5x", 60));
    EXPECT_TRUE(isGameVersionAtLeast("26.60.1", 60));
}

// --- BedrockWireCodec tests ---

TEST(BedrockWireCodecTest, ParsesSetTimeAndRejectsTruncated) {
    for (int32_t const time : {int32_t{0}, int32_t{13000}, int32_t{-1}, std::numeric_limits<int32_t>::min()}) {
        ByteBuffer buf;
        buf.writeVarInt(time);
        auto const parsed = parseSetTime(buf.view());
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed->time, time);
    }
    EXPECT_FALSE(parseSetTime({}).has_value());
    EXPECT_FALSE(parseSetTime(std::string_view{"\x80", 1}).has_value());
}

TEST(BedrockWireCodecTest, ParsesLevelEventAndRejectsTruncated) {
    ByteBuffer buf;
    buf.writeVarInt(3001);
    buf.writeFloat(1.5f);
    buf.writeFloat(-64.0f);
    buf.writeFloat(8.25f);
    buf.writeVarInt(-7);

    auto const parsed = parseLevelEvent(buf.view());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->eventId, 3001);
    EXPECT_NEAR(parsed->x, 1.5f, 1e-4f);
    EXPECT_NEAR(parsed->y, -64.0f, 1e-4f);
    EXPECT_NEAR(parsed->z, 8.25f, 1e-4f);
    EXPECT_EQ(parsed->data, -7);

    EXPECT_FALSE(parseLevelEvent(std::string_view{"\x80", 1}).has_value());
    auto const truncated = buf.view().substr(0, buf.view().size() - 1);
    EXPECT_FALSE(parseLevelEvent(truncated).has_value());
    EXPECT_FALSE(
        parseLevelEvent(std::string_view{"\x01\x00\x00\x7f\x00\x00\x00\x00\x00\x00\x00\x00\x00", 13}).has_value()
    );
}

TEST(BedrockWireCodecTest, ParsesStartGameIdentityAndRejectsTruncated) {
    for (int64_t const expectedUid : {int64_t{12345}, int64_t{-42}}) {
        ByteBuffer sgBuf;
        sgBuf.writeVarInt64(expectedUid);
        sgBuf.writeUnsignedVarInt64(987654ULL);
        sgBuf.writeVarInt(1);
        sgBuf.writeFloat(12.5f);
        sgBuf.writeFloat(64.0f);
        sgBuf.writeFloat(-8.25f);
        sgBuf.writeFloat(-15.0f);
        sgBuf.writeFloat(135.0f);

        auto const parsed = parseStartGameIdentity(sgBuf.view());
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed->entityUniqueId, expectedUid);
        EXPECT_EQ(parsed->runtimeId, 987654ULL);
        EXPECT_EQ(parsed->gameType, 1);
        EXPECT_NEAR(parsed->x, 12.5f, 1e-4f);
        EXPECT_NEAR(parsed->y, 64.0f, 1e-4f);
        EXPECT_NEAR(parsed->z, -8.25f, 1e-4f);
        EXPECT_NEAR(parsed->pitch, -15.0f, 1e-4f);
        EXPECT_NEAR(parsed->yaw, 135.0f, 1e-4f);
    }
    EXPECT_FALSE(parseStartGameIdentity(std::string_view{"\x01\x02", 2}).has_value());
}

TEST(BedrockWireCodecTest, ParsesAddActorHeaderAndRemoveActorUniqueId) {
    ByteBuffer aaBuf;
    aaBuf.writeVarInt64(-3001);
    aaBuf.writeUnsignedVarInt64(6001ULL);
    aaBuf.writeString("minecraft:pig");
    aaBuf.writeFloat(5.0f);
    aaBuf.writeFloat(64.0f);
    aaBuf.writeFloat(6.0f);
    aaBuf.writeFloat(0.0f);
    aaBuf.writeFloat(0.0f);
    aaBuf.writeFloat(0.0f);
    aaBuf.writeFloat(5.0f);
    aaBuf.writeFloat(45.0f);
    aaBuf.writeFloat(50.0f);
    aaBuf.writeFloat(40.0f);

    auto const parsedActor = parseAddActorHeader(aaBuf.view());
    ASSERT_TRUE(parsedActor.has_value());
    EXPECT_EQ(parsedActor->uniqueId, -3001);
    EXPECT_EQ(parsedActor->runtimeId, 6001ULL);
    EXPECT_EQ(parsedActor->actorType, "minecraft:pig");
    EXPECT_NEAR(parsedActor->x, 5.0f, 1e-4f);
    EXPECT_NEAR(parsedActor->y, 64.0f, 1e-4f);
    EXPECT_NEAR(parsedActor->z, 6.0f, 1e-4f);
    EXPECT_NEAR(parsedActor->pitch, 5.0f, 1e-4f);
    EXPECT_NEAR(parsedActor->yaw, 45.0f, 1e-4f);
    EXPECT_NEAR(parsedActor->headYaw, 50.0f, 1e-4f);
    EXPECT_NEAR(parsedActor->bodyYaw, 40.0f, 1e-4f);

    ByteBuffer raBuf;
    raBuf.writeVarInt64(-3001);
    auto const parsedRemove = parseRemoveActorUniqueId(raBuf.view());
    ASSERT_TRUE(parsedRemove.has_value());
    EXPECT_EQ(*parsedRemove, -3001);
}

TEST(BedrockWireCodecTest, EncodesAndParsesMinimalAddPlayerWithOptionalFlag) {
    std::size_t addPlayerTrueSize  = 0;
    std::size_t addPlayerFalseSize = 0;

    for (bool const includeOpt : {true, false}) {
        MinimalAddPlayerSpec spec;
        spec.uuid                            = kAliceUuid;
        spec.name                            = "Alice";
        spec.runtimeId                       = 7777ULL;
        spec.uniqueId                        = -7777;
        spec.x                               = 10.5f;
        spec.y                               = 72.0f;
        spec.z                               = -20.25f;
        spec.pitch                           = 12.0f;
        spec.yaw                             = -45.0f;
        spec.headYaw                         = -40.0f;
        spec.gameType                        = 2;
        spec.includePassengerOfBlockOptional = includeOpt;

        std::string const encoded = encodeMinimalAddPlayer(spec);
        if (includeOpt) {
            addPlayerTrueSize = encoded.size();
        } else {
            addPlayerFalseSize = encoded.size();
        }

        auto const parsed = parseAddPlayerHeader(encoded);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_TRUE(parsed->uuid == kAliceUuid);
        EXPECT_EQ(parsed->name, "Alice");
        EXPECT_EQ(parsed->runtimeId, 7777ULL);
        EXPECT_NEAR(parsed->x, 10.5f, 1e-4f);
        EXPECT_NEAR(parsed->y, 72.0f, 1e-4f);
        EXPECT_NEAR(parsed->z, -20.25f, 1e-4f);
        EXPECT_NEAR(parsed->pitch, 12.0f, 1e-4f);
        EXPECT_NEAR(parsed->yaw, -45.0f, 1e-4f);
        EXPECT_NEAR(parsed->headYaw, -40.0f, 1e-4f);
    }
    EXPECT_EQ(addPlayerTrueSize, addPlayerFalseSize + 1u);
}

TEST(BedrockWireCodecTest, Encodes12660MinimalAddPlayerWithZeroPropertyBlock) {
    MinimalAddPlayerSpec spec2660;
    spec2660.uuid                            = kSyntheticRecordedPlayerUuid;
    spec2660.name                            = "Alex";
    spec2660.runtimeId                       = kRecordedPlayerRuntimeId;
    spec2660.uniqueId                        = kRecordedPlayerUniqueId;
    spec2660.x                               = -526.24f;
    spec2660.y                               = 63.0f;
    spec2660.z                               = -125.23f;
    spec2660.pitch                           = 5.0f;
    spec2660.yaw                             = 120.0f;
    spec2660.headYaw                         = 120.0f;
    spec2660.gameType                        = 0;
    spec2660.includePassengerOfBlockOptional = true;

    std::string const encoded2660 = encodeMinimalAddPlayer(spec2660);
    EXPECT_EQ(encoded2660.size(), 119u);
    if (encoded2660.size() >= 75u) {
        for (std::size_t off = 67u; off <= 74u; ++off) {
            EXPECT_EQ(static_cast<uint8_t>(encoded2660[off]), 0x00u);
        }
    }

    auto const header2660 = parseAddPlayerHeader(encoded2660);
    ASSERT_TRUE(header2660.has_value());
    EXPECT_EQ(header2660->name, "Alex");
    EXPECT_EQ(header2660->runtimeId, kRecordedPlayerRuntimeId);
    EXPECT_NEAR(header2660->x, -526.24f, 1e-3f);
    EXPECT_NEAR(header2660->y, 63.0f, 1e-3f);
    EXPECT_NEAR(header2660->z, -125.23f, 1e-3f);
}

TEST(BedrockWireCodecTest, ParsesAndRemapsPlayerListAddEntries) {
    std::string const skinTail{"\xde\xad\xbe\xef\x00\x01\x02\x03trailing_skin_blob", 26};

    auto verifyPlayerListAddAndRemap = [&](bool cerealFormat, uint32_t count) {
        ByteBuffer plBuf;
        if (cerealFormat) {
            plBuf.writeUnsignedVarInt(count);
            plBuf.writeByte(1u);
            plBuf.writeByte(0u);
        } else {
            plBuf.writeByte(0u);
            plBuf.writeUnsignedVarInt(count);
        }
        plBuf.write(kAliceUuid.data(), kAliceUuid.size());
        plBuf.writeVarInt64(1001);
        plBuf.writeString("Alice");
        plBuf.write(skinTail.data(), skinTail.size());

        auto const entries = parsePlayerListHeaderEntries(plBuf.view());
        ASSERT_EQ(entries.size(), 1u);
        EXPECT_FALSE(entries[0].isRemove);
        EXPECT_TRUE(entries[0].uuid == kAliceUuid);
        EXPECT_EQ(entries[0].uniqueId, 1001);
        EXPECT_EQ(entries[0].name, "Alice");

        auto const remapped = remapPlayerListFirstEntry(
            plBuf.view(),
            int64_t{1001},
            kAliceUuid,
            kRecordedPlayerUniqueId,
            kSyntheticRecordedPlayerUuid
        );
        ASSERT_TRUE(remapped.has_value());
        auto const remappedEntries = parsePlayerListHeaderEntries(*remapped);
        ASSERT_EQ(remappedEntries.size(), 1u);
        EXPECT_FALSE(remappedEntries[0].isRemove);
        EXPECT_TRUE(remappedEntries[0].uuid == kSyntheticRecordedPlayerUuid);
        EXPECT_EQ(remappedEntries[0].uniqueId, kRecordedPlayerUniqueId);
        EXPECT_EQ(remappedEntries[0].name, "Alice");

        std::string_view const remappedSv(*remapped);
        ASSERT_GE(remappedSv.size(), skinTail.size());
        EXPECT_EQ(remappedSv.substr(remappedSv.size() - skinTail.size()), skinTail);

        EXPECT_FALSE(remapPlayerListFirstEntry(
                         plBuf.view(),
                         int64_t{-999},
                         kAliceUuid,
                         kRecordedPlayerUniqueId,
                         kSyntheticRecordedPlayerUuid
        )
                         .has_value());
    };

    verifyPlayerListAddAndRemap(true, 1u);
    verifyPlayerListAddAndRemap(true, 2u);
    verifyPlayerListAddAndRemap(false, 1u);
}

TEST(BedrockWireCodecTest, ParsesCerealAndLegacyPlayerListRemoveEntries) {
    {
        ByteBuffer remCereal;
        remCereal.writeUnsignedVarInt(1u);
        remCereal.writeByte(0u);
        remCereal.writeByte(1u);
        remCereal.write(kAliceUuid.data(), kAliceUuid.size());
        auto const parsedRemCereal = parsePlayerListHeaderEntries(remCereal.view());
        ASSERT_EQ(parsedRemCereal.size(), 1u);
        EXPECT_TRUE(parsedRemCereal[0].isRemove);
        EXPECT_TRUE(parsedRemCereal[0].uuid == kAliceUuid);
    }
    {
        ByteBuffer remLegacy;
        remLegacy.writeByte(1u);
        remLegacy.writeUnsignedVarInt(1u);
        remLegacy.write(kAliceUuid.data(), kAliceUuid.size());
        auto const parsedRemLegacy = parsePlayerListHeaderEntries(remLegacy.view());
        ASSERT_EQ(parsedRemLegacy.size(), 1u);
        EXPECT_TRUE(parsedRemLegacy[0].isRemove);
        EXPECT_TRUE(parsedRemLegacy[0].uuid == kAliceUuid);
    }
}

TEST(BedrockWireCodecTest, EncodesMovePlayerWithTeleportData) {
    std::string const movePlayerBytes =
        encodeMovePlayer(kRecordedPlayerRuntimeId, 1.0f, 65.5f, -3.0f, 10.0f, 90.0f, 95.0f, true, 42ULL, true);
    ByteBuffer mpBuf(movePlayerBytes);
    auto const ridRes    = mpBuf.getUnsignedVarInt64();
    auto const pxRes     = mpBuf.getFloat();
    auto const pyRes     = mpBuf.getFloat();
    auto const pzRes     = mpBuf.getFloat();
    auto const ptRes     = mpBuf.getFloat();
    auto const ywRes     = mpBuf.getFloat();
    auto const hyRes     = mpBuf.getFloat();
    auto const modeRes   = mpBuf.getByte();
    auto const ogRes     = mpBuf.getBool();
    auto const rideRes   = mpBuf.getUnsignedVarInt64();
    auto const hasTpData = mpBuf.getBool();
    auto const cause     = mpBuf.getUnsignedInt();
    auto const srcType   = mpBuf.getUnsignedInt();
    auto const tickRes   = mpBuf.getUnsignedVarInt64();

    ASSERT_TRUE(ridRes.has_value());
    EXPECT_EQ(ridRes.value(), kRecordedPlayerRuntimeId);
    ASSERT_TRUE(pxRes.has_value() && pyRes.has_value() && pzRes.has_value());
    EXPECT_NEAR(pxRes.value(), 1.0f, 1e-4f);
    EXPECT_NEAR(pyRes.value(), 65.5f, 1e-4f);
    EXPECT_NEAR(pzRes.value(), -3.0f, 1e-4f);
    ASSERT_TRUE(ptRes.has_value() && ywRes.has_value() && hyRes.has_value());
    EXPECT_NEAR(ptRes.value(), 10.0f, 1e-4f);
    EXPECT_NEAR(ywRes.value(), 90.0f, 1e-4f);
    EXPECT_NEAR(hyRes.value(), 95.0f, 1e-4f);
    ASSERT_TRUE(modeRes.has_value() && ogRes.has_value());
    EXPECT_EQ(modeRes.value(), 2u);
    EXPECT_TRUE(ogRes.value());
    ASSERT_TRUE(rideRes.has_value() && hasTpData.has_value() && cause.has_value() && srcType.has_value());
    EXPECT_EQ(rideRes.value(), 0ULL);
    EXPECT_TRUE(hasTpData.value());
    EXPECT_EQ(cause.value(), 0u);
    EXPECT_EQ(srcType.value(), 0u);
    ASSERT_TRUE(tickRes.has_value());
    EXPECT_EQ(tickRes.value(), 42ULL);
    EXPECT_EQ(mpBuf.mReadPointer, movePlayerBytes.size());
}

TEST(BedrockWireCodecTest, EncodesMovePlayerWithoutTeleportAcrossOptionalLayouts) {
    std::string const moveNoTpOpt =
        encodeMovePlayer(kRecordedPlayerRuntimeId, 1.0f, 65.5f, -3.0f, 10.0f, 90.0f, 95.0f, true, 42ULL, false, true);
    {
        ByteBuffer buf(moveNoTpOpt);
        (void)buf.getUnsignedVarInt64();
        for (int i = 0; i < 6; ++i) {
            (void)buf.getFloat();
        }
        auto const mode  = buf.getByte();
        auto const og    = buf.getBool();
        auto const ride  = buf.getUnsignedVarInt64();
        auto const tpOpt = buf.getBool();
        auto const tick  = buf.getUnsignedVarInt64();
        ASSERT_TRUE(mode.has_value() && og.has_value() && ride.has_value() && tpOpt.has_value() && tick.has_value());
        EXPECT_EQ(mode.value(), 0u);
        EXPECT_TRUE(og.value());
        EXPECT_EQ(ride.value(), 0ULL);
        EXPECT_FALSE(tpOpt.value());
        EXPECT_EQ(tick.value(), 42ULL);
        EXPECT_EQ(buf.mReadPointer, moveNoTpOpt.size());
    }

    std::string const moveNoTpLegacy =
        encodeMovePlayer(kRecordedPlayerRuntimeId, 1.0f, 65.5f, -3.0f, 10.0f, 90.0f, 95.0f, true, 42ULL, false, false);
    EXPECT_EQ(moveNoTpLegacy.size() + 1u, moveNoTpOpt.size());
    {
        ByteBuffer buf(moveNoTpLegacy);
        (void)buf.getUnsignedVarInt64();
        for (int i = 0; i < 6; ++i) {
            (void)buf.getFloat();
        }
        auto const mode = buf.getByte();
        auto const og   = buf.getBool();
        auto const ride = buf.getUnsignedVarInt64();
        auto const tick = buf.getUnsignedVarInt64();
        ASSERT_TRUE(mode.has_value() && og.has_value() && ride.has_value() && tick.has_value());
        EXPECT_EQ(mode.value(), 0u);
        EXPECT_TRUE(og.value());
        EXPECT_EQ(ride.value(), 0ULL);
        EXPECT_EQ(tick.value(), 42ULL);
        EXPECT_EQ(buf.mReadPointer, moveNoTpLegacy.size());
    }
}

TEST(BedrockWireCodecTest, EncodesMoveAbsoluteActor) {
    std::string const moveActorBytes =
        encodeMoveAbsoluteActor(6001ULL, 4.0f, 68.0f, 9.0f, 0.0f, 90.0f, 180.0f, true, false);
    ByteBuffer maBuf(moveActorBytes);
    auto const maRid   = maBuf.getUnsignedVarInt64();
    auto const maFlags = maBuf.getByte();
    auto const maX     = maBuf.getFloat();
    auto const maY     = maBuf.getFloat();
    auto const maZ     = maBuf.getFloat();
    auto const maPitch = maBuf.getByte();
    auto const maYaw   = maBuf.getByte();
    auto const maHead  = maBuf.getByte();

    ASSERT_TRUE(maRid.has_value() && maFlags.has_value());
    EXPECT_EQ(maRid.value(), 6001ULL);
    EXPECT_EQ(maFlags.value(), 1u);
    ASSERT_TRUE(maX.has_value() && maY.has_value() && maZ.has_value());
    EXPECT_NEAR(maX.value(), 4.0f, 1e-4f);
    EXPECT_NEAR(maY.value(), 68.0f, 1e-4f);
    EXPECT_NEAR(maZ.value(), 9.0f, 1e-4f);
    ASSERT_TRUE(maPitch.has_value() && maYaw.has_value() && maHead.has_value());
    EXPECT_EQ(maPitch.value(), 0u);
    EXPECT_EQ(maYaw.value(), 64u);
    EXPECT_EQ(maHead.value(), 128u);
    EXPECT_EQ(maBuf.mReadPointer, moveActorBytes.size());
}

std::string ruleBytes(
    std::string_view name,
    bool             editable,
    GameRuleType     type,
    std::uint8_t     boolByte  = 0,
    std::uint32_t    intBits   = 0,
    float            floatBits = 0.0f
) {
    ByteBuffer buf;
    buf.writeString(name);
    buf.writeBool(editable);
    buf.writeUnsignedVarInt(static_cast<std::uint32_t>(type));
    switch (type) {
    case GameRuleType::Invalid:
        break;
    case GameRuleType::Bool:
        buf.writeByte(boolByte);
        break;
    case GameRuleType::Int:
        buf.writeUnsignedInt(intBits);
        break;
    case GameRuleType::Float:
        buf.writeFloat(floatBits);
        break;
    }
    return std::string(buf.view());
}

TEST(BedrockWireCodecTest, ParsesAndEncodesGameRulesChanged) {
    {
        std::string const keep       = ruleBytes("keepInventory", true, GameRuleType::Bool, 1u);
        std::string const randomTick = ruleBytes("randomtickspeed", false, GameRuleType::Int, 0u, 0x01020304u);
        std::string const spawn      = ruleBytes("spawnradius", true, GameRuleType::Float, 0u, 0u, 8.5f);
        std::string const invalid    = ruleBytes("unused", false, GameRuleType::Invalid);
        ByteBuffer        rules;
        rules.writeUnsignedVarInt(4u);
        rules.write(keep.data(), keep.size());
        rules.write(randomTick.data(), randomTick.size());
        rules.write(spawn.data(), spawn.size());
        rules.write(invalid.data(), invalid.size());

        auto const parsed = parseGameRulesChanged(rules.view());
        ASSERT_TRUE(parsed.has_value());
        ASSERT_EQ(parsed->rules.size(), 4u);
        EXPECT_EQ(parsed->rules[0].name, "keepInventory");
        EXPECT_TRUE(parsed->rules[0].editable);
        EXPECT_EQ(parsed->rules[0].type, GameRuleType::Bool);
        EXPECT_TRUE(parsed->rules[0].boolValue);
        EXPECT_EQ(parsed->rules[1].type, GameRuleType::Int);
        EXPECT_EQ(parsed->rules[1].intBits, 0x01020304u);
        EXPECT_EQ(parsed->rules[2].type, GameRuleType::Float);
        EXPECT_NEAR(parsed->rules[2].floatValue, 8.5f, 1e-4f);
        EXPECT_EQ(parsed->rules[3].type, GameRuleType::Invalid);

        std::string const encoded = encodeGameRulesChanged(parsed->rules);
        EXPECT_EQ(encoded, std::string(rules.view()));
    }

    EXPECT_FALSE(parseGameRulesChanged({}).has_value());
    EXPECT_FALSE(parseGameRulesChanged(std::string_view{"\x80", 1}).has_value());
    std::string const truncated = ruleBytes("keepInventory", true, GameRuleType::Bool, 1u);
    ByteBuffer        shortPacket;
    shortPacket.writeUnsignedVarInt(1u);
    shortPacket.write(truncated.data(), truncated.size() - 1u);
    EXPECT_FALSE(parseGameRulesChanged(shortPacket.view()).has_value());
}

TEST(BedrockWireCodecTest, RejectsUnknownGameRuleValueEncoding) {
    ByteBuffer rules;
    rules.writeUnsignedVarInt(1u);
    rules.writeString("doFireTick");
    rules.writeBool(true);
    rules.writeUnsignedVarInt(4u);
    rules.writeByte(1u);
    EXPECT_FALSE(parseGameRulesChanged(rules.view()).has_value());
}

// --- SubChunk codec tests ---

TEST(SubChunkCodecTest, ParsesSubChunkPacketEntriesAndRejectsTruncated) {
    SyntheticSubChunkPacket const     subPkt = buildSyntheticSubChunkPacket();
    std::vector<IndexedSubChunkEntry> indexed;
    ASSERT_TRUE(parseSubChunkPacketEntries(subPkt.packetBytes, indexed));
    ASSERT_EQ(indexed.size(), 2u);
    EXPECT_TRUE((indexed[0].coord == SubChunkCoord{0, -32, 3, -6}));
    EXPECT_EQ(indexed[0].rawTailAfterOffset, subPkt.expectedTail0);
    EXPECT_TRUE((indexed[1].coord == SubChunkCoord{0, -33, 8, -11}));
    EXPECT_EQ(indexed[1].rawTailAfterOffset, subPkt.expectedTail1);

    std::vector<IndexedSubChunkEntry> badOut;
    std::string_view const            subView(subPkt.packetBytes);
    EXPECT_FALSE(parseSubChunkPacketEntries(subView.substr(0, subView.size() - 1u), badOut));
    EXPECT_TRUE(badOut.empty());
}

TEST(SubChunkCodecTest, DecodesCerealSubChunkRequestAndEncodesResponse) {
    SyntheticSubChunkPacket const     subPkt = buildSyntheticSubChunkPacket();
    std::vector<IndexedSubChunkEntry> indexed;
    ASSERT_TRUE(parseSubChunkPacketEntries(subPkt.packetBytes, indexed));

    std::unordered_map<SubChunkCoord, std::string, SubChunkCoordHash> index;
    for (auto const& item : indexed) {
        index.emplace(item.coord, item.rawTailAfterOffset);
    }

    ByteBuffer reqPkt;
    reqPkt.writeUnsignedInt(0u);
    reqPkt.writeUnsignedInt(2u);
    reqPkt.writeByte(static_cast<uint8_t>(int8_t{1}));
    reqPkt.writeByte(static_cast<uint8_t>(int8_t{-1}));
    reqPkt.writeByte(static_cast<uint8_t>(int8_t{2}));
    reqPkt.writeByte(static_cast<uint8_t>(int8_t{6}));
    reqPkt.writeByte(static_cast<uint8_t>(int8_t{2}));
    reqPkt.writeByte(static_cast<uint8_t>(int8_t{2}));
    reqPkt.writeUnsignedInt(static_cast<uint32_t>(int32_t{-33}));
    reqPkt.writeUnsignedInt(static_cast<uint32_t>(int32_t{4}));
    reqPkt.writeUnsignedInt(static_cast<uint32_t>(int32_t{-8}));

    auto const decodedReq = decodeSubChunkRequestPacket(reqPkt.view());
    ASSERT_TRUE(decodedReq.has_value());
    EXPECT_EQ(decodedReq->dimension, 0);
    EXPECT_EQ(decodedReq->centerX, -33);
    EXPECT_EQ(decodedReq->centerY, 4);
    EXPECT_EQ(decodedReq->centerZ, -8);
    EXPECT_EQ(decodedReq->offsets.size(), 2u);

    std::size_t       matchedCount = 0;
    std::size_t       allAirCount  = 0;
    std::string const response     = encodeSubChunkResponsePacket(
        decodedReq->dimension,
        decodedReq->centerX,
        decodedReq->centerY,
        decodedReq->centerZ,
        decodedReq->offsets,
        index,
        &matchedCount,
        &allAirCount
    );
    EXPECT_FALSE(response.empty());
    EXPECT_EQ(matchedCount, 1u);
    EXPECT_EQ(allAirCount, 1u);

    std::vector<IndexedSubChunkEntry> reparsed;
    ASSERT_TRUE(parseSubChunkPacketEntries(response, reparsed));
    ASSERT_EQ(reparsed.size(), 2u);
    EXPECT_TRUE((reparsed[0].coord == SubChunkCoord{0, -32, 3, -6}));
    EXPECT_EQ(reparsed[0].rawTailAfterOffset, subPkt.expectedTail0);
    EXPECT_TRUE((reparsed[1].coord == SubChunkCoord{0, -27, 6, -6}));
    std::string const expectedAllAir("\x06\x00\x00\x00\x00\x00\x00", 7);
    EXPECT_EQ(reparsed[1].rawTailAfterOffset, expectedAllAir);
}

[[nodiscard]] std::string encodeFixedSubChunkRequest(
    int32_t                                   dimension,
    std::vector<SubChunkRequestOffset> const& offsets,
    int32_t                                   centerX,
    int32_t                                   centerY,
    int32_t                                   centerZ
) {
    ByteBuffer buf;
    buf.writeUnsignedInt(static_cast<uint32_t>(dimension));
    buf.writeUnsignedInt(static_cast<uint32_t>(offsets.size()));
    for (auto const& off : offsets) {
        buf.writeByte(static_cast<uint8_t>(off.dx));
        buf.writeByte(static_cast<uint8_t>(off.dy));
        buf.writeByte(static_cast<uint8_t>(off.dz));
    }
    buf.writeUnsignedInt(static_cast<uint32_t>(centerX));
    buf.writeUnsignedInt(static_cast<uint32_t>(centerY));
    buf.writeUnsignedInt(static_cast<uint32_t>(centerZ));
    return std::string(buf.view());
}

TEST(SubChunkCodecTest, DecodesFixedWidthSubChunkRequest) {
    std::vector<SubChunkRequestOffset> const offsets{
        SubChunkRequestOffset{.dx = 1,    .dy = -1,  .dz = 2 },
        SubChunkRequestOffset{.dx = -128, .dy = 127, .dz = -3},
        SubChunkRequestOffset{.dx = 0,    .dy = 4,   .dz = -6},
    };
    std::string const encoded = encodeFixedSubChunkRequest(0, offsets, -33, -4, -8);

    auto const decoded = decodeSubChunkRequestPacket(encoded);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->dimension, 0);
    EXPECT_EQ(decoded->centerX, -33);
    EXPECT_EQ(decoded->centerY, -4);
    EXPECT_EQ(decoded->centerZ, -8);
    ASSERT_EQ(decoded->offsets.size(), 3u);
    EXPECT_EQ(decoded->offsets[0].dx, 1);
    EXPECT_EQ(decoded->offsets[0].dy, -1);
    EXPECT_EQ(decoded->offsets[0].dz, 2);
    EXPECT_EQ(decoded->offsets[1].dx, -128);
    EXPECT_EQ(decoded->offsets[1].dy, 127);
    EXPECT_EQ(decoded->offsets[1].dz, -3);
    EXPECT_EQ(decoded->offsets[2].dx, 0);
    EXPECT_EQ(decoded->offsets[2].dy, 4);
    EXPECT_EQ(decoded->offsets[2].dz, -6);

    std::string const reencoded = encodeFixedSubChunkRequest(
        decoded->dimension,
        decoded->offsets,
        decoded->centerX,
        decoded->centerY,
        decoded->centerZ
    );
    EXPECT_EQ(reencoded, encoded);
}

TEST(SubChunkCodecTest, DecodesEmptySubChunkRequest) {
    std::string const encoded = encodeFixedSubChunkRequest(2, {}, 10, -1, 0);
    EXPECT_EQ(encoded.size(), 20u);

    auto const decoded = decodeSubChunkRequestPacket(encoded);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->dimension, 2);
    EXPECT_EQ(decoded->centerX, 10);
    EXPECT_EQ(decoded->centerY, -1);
    EXPECT_EQ(decoded->centerZ, 0);
    EXPECT_TRUE(decoded->offsets.empty());
}

TEST(SubChunkCodecTest, RejectsTruncatedSubChunkRequest) {
    std::vector<SubChunkRequestOffset> const one{
        SubChunkRequestOffset{.dx = 1, .dy = -1, .dz = 2}
    };
    std::string const encoded = encodeFixedSubChunkRequest(0, one, -33, 4, -8);
    ASSERT_GT(encoded.size(), 1u);
    EXPECT_FALSE(decodeSubChunkRequestPacket(std::string_view(encoded).substr(0, encoded.size() - 1u)).has_value());
    EXPECT_FALSE(decodeSubChunkRequestPacket(std::string_view(encoded).substr(0, 19u)).has_value());
    EXPECT_FALSE(decodeSubChunkRequestPacket({}).has_value());
}

TEST(SubChunkCodecTest, RejectsTrailingBytesInSubChunkRequest) {
    std::vector<SubChunkRequestOffset> const one{
        SubChunkRequestOffset{.dx = 1, .dy = 2, .dz = 3}
    };
    std::string encoded = encodeFixedSubChunkRequest(0, one, 0, 0, 0);
    encoded.push_back('\x00');
    EXPECT_FALSE(decodeSubChunkRequestPacket(encoded).has_value());
}

TEST(SubChunkCodecTest, RejectsOversizedSubChunkRequestCount) {
    constexpr uint32_t kOverCap = 4097u;
    ByteBuffer         buf;
    buf.writeUnsignedInt(0u);
    buf.writeUnsignedInt(kOverCap);
    buf.write(
        std::string(static_cast<std::size_t>(kOverCap) * 3u + 12u, '\0').data(),
        static_cast<std::size_t>(kOverCap) * 3u + 12u
    );
    EXPECT_FALSE(decodeSubChunkRequestPacket(buf.view()).has_value());
}

[[nodiscard]] std::string encodeDimensionDataModernEntry(
    std::string_view               name,
    int32_t                        minHeight,
    int32_t                        heightRange,
    int32_t                        generatorType,
    int32_t                        dimensionType,
    std::array<uint8_t, 16> const& packId,
    std::string_view               defaultBiome,
    int32_t                        cloudHeight,
    uint8_t                        renderClouds
) {
    ByteBuffer buf;
    buf.writeString(name);
    buf.writeVarInt(minHeight);
    buf.writeVarInt(heightRange);
    buf.writeVarInt(generatorType);
    buf.writeVarInt(dimensionType);
    buf.write(packId.data(), packId.size());
    buf.writeString(defaultBiome);
    buf.writeVarInt(cloudHeight);
    buf.writeByte(renderClouds);
    return std::string(buf.view());
}

[[nodiscard]] std::string
encodeDimensionDataLegacyEntry(std::string_view name, int32_t maxHeight, int32_t minHeight, int32_t generatorType) {
    ByteBuffer buf;
    buf.writeString(name);
    buf.writeVarInt(maxHeight);
    buf.writeVarInt(minHeight);
    buf.writeVarInt(generatorType);
    return std::string(buf.view());
}

TEST(BedrockWireCodecTest, ValidatesRecordedHeightRanges) {
    EXPECT_TRUE(playback::core::replay::isValidRecordedHeightRange(-64, 320));
    EXPECT_TRUE(playback::core::replay::isValidRecordedHeightRange(0, 128));
    EXPECT_TRUE(playback::core::replay::isValidRecordedHeightRange(0, 256));
    EXPECT_TRUE(playback::core::replay::isValidRecordedHeightRange(-32768, 32752));

    EXPECT_FALSE(playback::core::replay::isValidRecordedHeightRange(0, 0));
    EXPECT_FALSE(playback::core::replay::isValidRecordedHeightRange(-64, 321));
    EXPECT_FALSE(playback::core::replay::isValidRecordedHeightRange(-60, 320));
    EXPECT_FALSE(playback::core::replay::isValidRecordedHeightRange(0, 130));
    EXPECT_FALSE(playback::core::replay::isValidRecordedHeightRange(320, -64));
    EXPECT_FALSE(playback::core::replay::isValidRecordedHeightRange(128, 0));
    EXPECT_FALSE(playback::core::replay::isValidRecordedHeightRange(-32784, 0));
    EXPECT_FALSE(playback::core::replay::isValidRecordedHeightRange(0, 32768));
    EXPECT_FALSE(playback::core::replay::isValidRecordedHeightRange(-32768, 32768));
}

TEST(BedrockWireCodecTest, ParsesDimensionDataModernMultiEntry) {
    constexpr std::array<uint8_t, 16> kZeroPackId{};
    constexpr std::array<uint8_t, 16> kCustomPackId{
        0x01,
        0x23,
        0x45,
        0x67,
        0x89,
        0xab,
        0xcd,
        0xef,
        0xfe,
        0xdc,
        0xba,
        0x98,
        0x76,
        0x54,
        0x32,
        0x10,
    };

    ByteBuffer payload;
    payload.writeUnsignedVarInt(3u);
    auto const nether = encodeDimensionDataModernEntry("minecraft:nether", 0, 128, 1, 1, kZeroPackId, "hell", 192, 0u);
    auto const theEnd =
        encodeDimensionDataModernEntry("minecraft:the_end", 0, 256, 2, 2, kZeroPackId, "the_end", 128, 0u);
    auto const custom =
        encodeDimensionDataModernEntry("custom:sky_realm", -64, 384, 4, 1000, kCustomPackId, "plains", 256, 1u);
    payload.write(nether.data(), nether.size());
    payload.write(theEnd.data(), theEnd.size());
    payload.write(custom.data(), custom.size());

    auto const parsed = parseDimensionData(payload.view());
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->definitions.size(), 3u);

    auto const& d0 = parsed->definitions[0];
    EXPECT_EQ(d0.name, "minecraft:nether");
    EXPECT_EQ(d0.minHeight, 0);
    EXPECT_EQ(d0.maxHeight, 128);
    EXPECT_EQ(d0.generatorType, 1);
    ASSERT_TRUE(d0.dimensionType.has_value());
    EXPECT_EQ(*d0.dimensionType, 1);
    ASSERT_TRUE(d0.packId.has_value());
    EXPECT_EQ(*d0.packId, kZeroPackId);
    ASSERT_TRUE(d0.defaultBiome.has_value());
    EXPECT_EQ(*d0.defaultBiome, "hell");
    ASSERT_TRUE(d0.cloudHeight.has_value());
    EXPECT_EQ(*d0.cloudHeight, 192);
    ASSERT_TRUE(d0.renderClouds.has_value());
    EXPECT_FALSE(*d0.renderClouds);

    auto const& d1 = parsed->definitions[1];
    EXPECT_EQ(d1.name, "minecraft:the_end");
    EXPECT_EQ(d1.minHeight, 0);
    EXPECT_EQ(d1.maxHeight, 256);
    EXPECT_EQ(d1.generatorType, 2);
    ASSERT_TRUE(d1.dimensionType.has_value());
    EXPECT_EQ(*d1.dimensionType, 2);
    ASSERT_TRUE(d1.packId.has_value());
    EXPECT_EQ(*d1.packId, kZeroPackId);
    ASSERT_TRUE(d1.defaultBiome.has_value());
    EXPECT_EQ(*d1.defaultBiome, "the_end");
    ASSERT_TRUE(d1.cloudHeight.has_value());
    EXPECT_EQ(*d1.cloudHeight, 128);
    ASSERT_TRUE(d1.renderClouds.has_value());
    EXPECT_FALSE(*d1.renderClouds);

    auto const& d2 = parsed->definitions[2];
    EXPECT_EQ(d2.name, "custom:sky_realm");
    EXPECT_EQ(d2.minHeight, -64);
    EXPECT_EQ(d2.maxHeight, 320);
    EXPECT_EQ(d2.generatorType, 4);
    ASSERT_TRUE(d2.dimensionType.has_value());
    EXPECT_EQ(*d2.dimensionType, 1000);
    ASSERT_TRUE(d2.packId.has_value());
    EXPECT_EQ(*d2.packId, kCustomPackId);
    ASSERT_TRUE(d2.defaultBiome.has_value());
    EXPECT_EQ(*d2.defaultBiome, "plains");
    ASSERT_TRUE(d2.cloudHeight.has_value());
    EXPECT_EQ(*d2.cloudHeight, 256);
    ASSERT_TRUE(d2.renderClouds.has_value());
    EXPECT_TRUE(*d2.renderClouds);
}

TEST(BedrockWireCodecTest, ParsesDimensionDataEmptyAndLegacy) {
    ByteBuffer emptyList;
    emptyList.writeUnsignedVarInt(0u);
    auto const emptyParsed = parseDimensionData(emptyList.view());
    ASSERT_TRUE(emptyParsed.has_value());
    EXPECT_TRUE(emptyParsed->definitions.empty());

    ByteBuffer legacyPayload;
    legacyPayload.writeUnsignedVarInt(2u);
    auto const nether    = encodeDimensionDataLegacyEntry("minecraft:nether", 128, 0, 1);
    auto const overworld = encodeDimensionDataLegacyEntry("minecraft:overworld", 320, -64, 1);
    legacyPayload.write(nether.data(), nether.size());
    legacyPayload.write(overworld.data(), overworld.size());

    auto const parsed = parseDimensionData(legacyPayload.view());
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->definitions.size(), 2u);

    auto const& d0 = parsed->definitions[0];
    EXPECT_EQ(d0.name, "minecraft:nether");
    EXPECT_EQ(d0.minHeight, 0);
    EXPECT_EQ(d0.maxHeight, 128);
    EXPECT_EQ(d0.generatorType, 1);
    EXPECT_FALSE(d0.dimensionType.has_value());
    EXPECT_FALSE(d0.packId.has_value());
    EXPECT_FALSE(d0.defaultBiome.has_value());
    EXPECT_FALSE(d0.cloudHeight.has_value());
    EXPECT_FALSE(d0.renderClouds.has_value());

    auto const& d1 = parsed->definitions[1];
    EXPECT_EQ(d1.name, "minecraft:overworld");
    EXPECT_EQ(d1.minHeight, -64);
    EXPECT_EQ(d1.maxHeight, 320);
    EXPECT_EQ(d1.generatorType, 1);
    EXPECT_FALSE(d1.dimensionType.has_value());
    EXPECT_FALSE(d1.packId.has_value());
    EXPECT_FALSE(d1.defaultBiome.has_value());
    EXPECT_FALSE(d1.cloudHeight.has_value());
    EXPECT_FALSE(d1.renderClouds.has_value());
}

TEST(BedrockWireCodecTest, RejectsInvalidDimensionDataPayloads) {
    EXPECT_FALSE(parseDimensionData({}).has_value());

    constexpr std::array<uint8_t, 16> kPackId{};
    ByteBuffer                        modernBuf;
    modernBuf.writeUnsignedVarInt(1u);
    auto const modernEntry = encodeDimensionDataModernEntry("minecraft:nether", 0, 128, 1, 1, kPackId, "hell", 192, 0u);
    modernBuf.write(modernEntry.data(), modernEntry.size());

    // Truncated modern payload
    EXPECT_FALSE(parseDimensionData(modernBuf.view().substr(0, modernBuf.view().size() - 1u)).has_value());

    // Trailing byte on modern payload
    std::string modernWithTrailing(modernBuf.view());
    modernWithTrailing.push_back('\x00');
    EXPECT_FALSE(parseDimensionData(modernWithTrailing).has_value());

    // Trailing byte on empty list
    EXPECT_FALSE(parseDimensionData(std::string_view("\x00\x00", 2)).has_value());

    // Invalid renderClouds (> 1)
    ByteBuffer badRenderClouds;
    badRenderClouds.writeUnsignedVarInt(1u);
    auto const badRenderEntry =
        encodeDimensionDataModernEntry("minecraft:nether", 0, 128, 1, 1, kPackId, "hell", 192, 2u);
    badRenderClouds.write(badRenderEntry.data(), badRenderEntry.size());
    EXPECT_FALSE(parseDimensionData(badRenderClouds.view()).has_value());

    // Non-positive heightRange (0 and negative)
    for (int32_t const badRange : {int32_t{0}, int32_t{-16}}) {
        ByteBuffer badHeight;
        badHeight.writeUnsignedVarInt(1u);
        auto const badEntry =
            encodeDimensionDataModernEntry("minecraft:nether", 0, badRange, 1, 1, kPackId, "hell", 192, 0u);
        badHeight.write(badEntry.data(), badEntry.size());
        EXPECT_FALSE(parseDimensionData(badHeight.view()).has_value());
    }

    // Overflowing minimumY + heightRange
    ByteBuffer overflowHeight;
    overflowHeight.writeUnsignedVarInt(1u);
    auto const overflowEntry = encodeDimensionDataModernEntry(
        "custom:overflow",
        std::numeric_limits<int32_t>::max(),
        16,
        1,
        1001,
        kPackId,
        "plains",
        192,
        1u
    );
    overflowHeight.write(overflowEntry.data(), overflowEntry.size());
    EXPECT_FALSE(parseDimensionData(overflowHeight.view()).has_value());

    // Legacy truncated, trailing byte, and inverted height
    ByteBuffer legacyBuf;
    legacyBuf.writeUnsignedVarInt(1u);
    auto const legacyEntry = encodeDimensionDataLegacyEntry("minecraft:nether", 128, 0, 1);
    legacyBuf.write(legacyEntry.data(), legacyEntry.size());
    EXPECT_FALSE(parseDimensionData(legacyBuf.view().substr(0, legacyBuf.view().size() - 1u)).has_value());

    std::string legacyWithTrailing(legacyBuf.view());
    legacyWithTrailing.push_back('\x01');
    EXPECT_FALSE(parseDimensionData(legacyWithTrailing).has_value());

    ByteBuffer invertedLegacy;
    invertedLegacy.writeUnsignedVarInt(1u);
    auto const invertedEntry = encodeDimensionDataLegacyEntry("minecraft:nether", 0, 128, 1);
    invertedLegacy.write(invertedEntry.data(), invertedEntry.size());
    EXPECT_FALSE(parseDimensionData(invertedLegacy.view()).has_value());

    // Count > 256 rejected
    ByteBuffer overCap;
    overCap.writeUnsignedVarInt(257u);
    EXPECT_FALSE(parseDimensionData(overCap.view()).has_value());
}

[[nodiscard]] std::string encodeSetDisplayObjectivePayload(
    std::string_view displaySlot,
    std::string_view objectiveName,
    std::string_view displayName,
    std::string_view criteriaName,
    int32_t          sortOrder
) {
    ByteBuffer buf;
    buf.writeString(displaySlot);
    buf.writeString(objectiveName);
    buf.writeString(displayName);
    buf.writeString(criteriaName);
    buf.writeVarInt(sortOrder);
    return std::move(buf.mBuffer);
}

TEST(BedrockWireCodecTest, ParsesSetDisplayObjectiveHeader) {
    auto const fullPayload = encodeSetDisplayObjectivePayload("sidebar", "kills", "Top Kills", "dummy", 1);
    auto const parsed      = parseSetDisplayObjectiveHeader(fullPayload);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->displaySlot, "sidebar");
    EXPECT_EQ(parsed->objectiveName, "kills");

    auto const emptyObjPayload = encodeSetDisplayObjectivePayload("list", "", "", "dummy", 0);
    auto const emptyObjParsed  = parseSetDisplayObjectiveHeader(emptyObjPayload);
    ASSERT_TRUE(emptyObjParsed.has_value());
    EXPECT_EQ(emptyObjParsed->displaySlot, "list");
    EXPECT_EQ(emptyObjParsed->objectiveName, "");

    // Empty payload and truncated payloads
    EXPECT_FALSE(parseSetDisplayObjectiveHeader({}).has_value());

    ByteBuffer onlySlot;
    onlySlot.writeString("sidebar");
    EXPECT_FALSE(parseSetDisplayObjectiveHeader(onlySlot.view()).has_value());

    ByteBuffer truncatedObjective;
    truncatedObjective.writeString("sidebar");
    truncatedObjective.writeUnsignedVarInt(10u);
    truncatedObjective.write("abc", 3u);
    EXPECT_FALSE(parseSetDisplayObjectiveHeader(truncatedObjective.view()).has_value());
}

TEST(BedrockWireCodecTest, RoundTripsAndValidatesRemoveObjective) {
    auto const encoded = encodeRemoveObjective("sidebar_stats");
    auto const parsed  = parseRemoveObjectiveName(encoded);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, "sidebar_stats");

    auto const emptyEncoded = encodeRemoveObjective("");
    auto const emptyParsed  = parseRemoveObjectiveName(emptyEncoded);
    ASSERT_TRUE(emptyParsed.has_value());
    EXPECT_EQ(*emptyParsed, "");

    // Trailing byte rejected
    std::string withTrailing = encoded;
    withTrailing.push_back('\x00');
    EXPECT_FALSE(parseRemoveObjectiveName(withTrailing).has_value());

    // Empty and truncated payloads rejected
    EXPECT_FALSE(parseRemoveObjectiveName({}).has_value());
    EXPECT_FALSE(parseRemoveObjectiveName(std::string_view(encoded).substr(0, encoded.size() - 1u)).has_value());
}

TEST(BedrockWireCodecTest, TracksScoreboardObjectivesAndBuildsRemovalPayloads) {
    playback::core::replay::ReplayScoreboardTracker tracker;
    EXPECT_TRUE(tracker.empty());
    EXPECT_EQ(tracker.size(), 0u);

    auto const objZ = encodeSetDisplayObjectivePayload("sidebar", "z_board", "Z", "dummy", 0);
    auto const objA = encodeSetDisplayObjectivePayload("list", "a_board", "A", "dummy", 1);
    auto const objM = encodeSetDisplayObjectivePayload("belowname", "m_board", "M", "dummy", 0);
    auto const objE = encodeSetDisplayObjectivePayload("sidebar", "", "Empty", "dummy", 0);

    // Observe SetDisplayObjective (107), dedup, and ignore empty objective names
    tracker.observePacket(PacketIds::SetDisplayObjective, objZ);
    tracker.observePacket(PacketIds::SetDisplayObjective, objA);
    tracker.observePacket(PacketIds::SetDisplayObjective, objZ);
    tracker.observePacket(PacketIds::SetDisplayObjective, objM);
    tracker.observePacket(PacketIds::SetDisplayObjective, objE);
    tracker.trackObjective("");
    tracker.observePacket(PacketIds::SetTime, objA); // unrelated packet ignored

    EXPECT_FALSE(tracker.empty());
    EXPECT_EQ(tracker.size(), 3u);
    EXPECT_TRUE(tracker.contains("a_board"));
    EXPECT_TRUE(tracker.contains("m_board"));
    EXPECT_TRUE(tracker.contains("z_board"));
    EXPECT_FALSE(tracker.contains(""));

    // Observe RemoveObjective (106)
    tracker.observePacket(PacketIds::RemoveObjective, encodeRemoveObjective("m_board"));
    EXPECT_EQ(tracker.size(), 2u);
    EXPECT_FALSE(tracker.contains("m_board"));

    // Deterministic sorted takeObjectives() clears tracker
    auto const taken = tracker.takeObjectives();
    ASSERT_EQ(taken.size(), 2u);
    EXPECT_EQ(taken[0], "a_board");
    EXPECT_EQ(taken[1], "z_board");
    EXPECT_TRUE(tracker.empty());
    EXPECT_EQ(tracker.size(), 0u);

    // Deterministic sorted takeRemovalPayloads() encodes RemoveObjective and clears tracker
    tracker.trackObjective("delta");
    tracker.trackObjective("alpha");
    tracker.trackObjective("charlie");
    tracker.untrackObjective("charlie");
    auto const payloads = tracker.takeRemovalPayloads();
    EXPECT_TRUE(tracker.empty());
    ASSERT_EQ(payloads.size(), 2u);

    auto const decoded0 = parseRemoveObjectiveName(payloads[0]);
    auto const decoded1 = parseRemoveObjectiveName(payloads[1]);
    ASSERT_TRUE(decoded0.has_value());
    ASSERT_TRUE(decoded1.has_value());
    EXPECT_EQ(*decoded0, "alpha");
    EXPECT_EQ(*decoded1, "delta");

    // clear() empties tracker
    tracker.trackObjective("temp_obj");
    EXPECT_EQ(tracker.size(), 1u);
    tracker.clear();
    EXPECT_TRUE(tracker.empty());
    EXPECT_EQ(tracker.size(), 0u);
}

} // namespace
} // namespace playback::core::protocol
