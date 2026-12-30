#include "fakes/FakeGame.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/PacketLifecycle.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/protocol/WorldConfiguration.h"
#include "playback/core/recording/TerrainPacketFilter.h"
#include "playback/core/replay/ChunkInjectionQueue.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayReloadState.h"
#include "playback/core/replay/ReplayScoreboardTracker.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/core/utils/Utf8Truncate.h"
#include "playback/game/caps/SessionCap.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "playback/core/format/ByteBuffer.h"
#include "testing/test_framework.h"

namespace playback::core::protocol {
namespace {

using playback::core::format::ByteBuffer;
using playback::packet::describePacketLifecycle;
using playback::packet::PacketLifecycle;
using playback::packet::packetLifecycleName;

constexpr std::optional<uint32_t> kSupportedModes[]{std::nullopt, 0u, 1u, 2u, 3u, 4u, 5u};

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

[[nodiscard]] std::string buildSyntheticSubChunkPacket() {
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

    // Entry 1: (dx=0, dy=4, dz=-3) with serialized data only.
    subPkt.writeByte(static_cast<uint8_t>(int8_t{0}));
    subPkt.writeByte(static_cast<uint8_t>(int8_t{4}));
    subPkt.writeByte(static_cast<uint8_t>(int8_t{-3}));
    subPkt.writeByte(1u);
    subPkt.writeByte(1u);
    subPkt.writeString(std::string_view("\xaa\xbb\xcc", 3));
    subPkt.writeByte(0u);
    subPkt.writeByte(0u);
    subPkt.writeByte(0u);
    subPkt.writeByte(0u);
    subPkt.writeByte(0u);
    return std::move(subPkt.mBuffer);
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

// --- PacketCodec tests ---

TEST(PacketCodecTest, EncodesSignedSetTime) {
    EXPECT_EQ(encodeSetTime(0), std::string(1, '\0'));
    EXPECT_EQ(encodeSetTime(-1), "\x01");
    EXPECT_EQ(encodeSetTime(6000), "\xe0\x5d");
    auto const time = parseSetTime(encodeSetTime(std::numeric_limits<int32_t>::min()));
    ASSERT_TRUE(time);
    EXPECT_EQ(time->time, std::numeric_limits<int32_t>::min());
}

TEST(PacketCodecTest, EncodesLevelEventWithSignedDataAndFloatPosition) {
    auto const payload = encodeLevelEvent(3001, 1.5f, -64.f, 8.25f, -7);
    EXPECT_EQ(payload, std::string("\xf2\x2e\x00\x00\xc0\x3f\x00\x00\x80\xc2\x00\x00\x04\x41\x0d", 15));
    auto const event = parseLevelEvent(payload);
    ASSERT_TRUE(event);
    EXPECT_EQ(event->eventId, 3001);
    EXPECT_FLOAT_EQ(event->x, 1.5f);
    EXPECT_FLOAT_EQ(event->y, -64.f);
    EXPECT_FLOAT_EQ(event->z, 8.25f);
    EXPECT_EQ(event->data, -7);
}

TEST(PacketCodecTest, ParsesSetTimeAndRejectsTruncated) {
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

TEST(PacketCodecTest, ParsesLevelEventAndRejectsTruncated) {
    ByteBuffer  buf;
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

TEST(PacketCodecTest, ParsesStartGameIdentityAndRejectsTruncated) {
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

TEST(PacketCodecTest, ParsesAddActorHeaderAndRemoveActorUniqueId) {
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

TEST(PacketCodecTest, ResolvesOnlyExplicitPlayerGameTypes) {
    for (int32_t mode : {0, 1, 2, 6}) {
        EXPECT_TRUE(isExplicitPlayerGameType(mode));
        EXPECT_EQ(resolvePlayerGameType(mode, 2), mode);
        EXPECT_EQ(resolvePlayerGameType(5, mode), mode);
        EXPECT_EQ(resolvePlayerGameType(-1, mode), mode);
    }
    for (int32_t mode : {-2, -1, 3, 4, 5, 7, 999}) {
        EXPECT_FALSE(isExplicitPlayerGameType(mode));
        EXPECT_EQ(resolvePlayerGameType(mode), 0);
        EXPECT_EQ(resolvePlayerGameType(mode, 5), 0);
    }
}

TEST(PacketCodecTest, InfersPlayerGameTypeFromEnabledAbilitiesInPriorityOrder) {
    constexpr uint32_t build = 1u, mine = 2u, instabuild = 1u << 11, noClip = 1u << 17;
    EXPECT_EQ(inferGameTypeFromAbilityFlags(UINT32_MAX, noClip | instabuild | build), 6);
    EXPECT_EQ(inferGameTypeFromAbilityFlags(instabuild | mine, noClip | instabuild | mine), 1);
    EXPECT_EQ(inferGameTypeFromAbilityFlags(UINT32_MAX, build), 0);
    EXPECT_EQ(inferGameTypeFromAbilityFlags(mine, UINT32_MAX), 0);
    EXPECT_EQ(inferGameTypeFromAbilityFlags(build, mine | noClip), 2);
    EXPECT_EQ(inferGameTypeFromAbilityFlags(UINT32_MAX, 0), 2);
}

TEST(PacketCodecTest, RoundTripsAndRemapsUpdatePlayerGameType) {
    auto const bytes = encodeUpdatePlayerGameType(-1, -42, 400);
    EXPECT_EQ(bytes, std::string("\x01\x53\x90\x03", 4));
    LocalPlayerRemapSpec spec;
    spec.sourceUniqueId = -42;
    spec.targetUniqueId = kRecordedPlayerUniqueId;
    auto const remapped = remapLocalPlayerPacket(PacketIds::UpdatePlayerGameType, bytes, spec);
    EXPECT_EQ(remapped.status, LocalPlayerRemapStatus::Remapped);
    EXPECT_EQ(remapped.payload, encodeUpdatePlayerGameType(-1, kRecordedPlayerUniqueId, 400));
    int64_t  target{};
    uint64_t tick{};
    EXPECT_EQ(extractUpdatePlayerGameType(remapped.payload, &target, &tick).value_or(99), -1);
    EXPECT_EQ(target, kRecordedPlayerUniqueId);
    EXPECT_EQ(tick, 400u);
    for (int32_t mode : {0, 1, 2, 5, 6}) {
        auto const packet = encodeUpdatePlayerGameType(mode, -42);
        EXPECT_EQ(extractUpdatePlayerGameType(packet, &target, &tick).value_or(99), mode);
        EXPECT_EQ(target, -42);
        EXPECT_EQ(tick, 0u);
    }
    for (size_t n = 0; n < bytes.size(); ++n)
        EXPECT_FALSE(extractUpdatePlayerGameType(std::string_view(bytes).substr(0, n)).has_value());
    EXPECT_FALSE(extractUpdatePlayerGameType(bytes + '\0').has_value());
}

void writeTestAttribute(ByteBuffer& out, std::string_view name, float current, bool modified = false) {
    for (float value : {-1.0f, 40.0f, current, 0.0f, 20.0f, 5.0f}) out.writeFloat(value);
    out.writeString(name);
    out.writeUnsignedVarInt(modified ? 1 : 0);
    if (!modified) return;
    out.writeString("modifier-id");
    out.writeString("bonus");
    out.writeFloat(2.5f);
    out.writeUnsignedInt(1);
    out.writeUnsignedInt(2);
    out.writeBool(true);
}

TEST(PacketCodecTest, RewritesOnlyHudAttributesAndStripsModifiersWhilePreservingTick) {
    constexpr uint64_t target = 1ull << 40;
    constexpr uint64_t tick   = (1ull << 48) + 7;
    ByteBuffer         input;
    input.writeUnsignedVarInt64(300);
    input.writeUnsignedVarInt(7);
    writeTestAttribute(input, "minecraft:health", 0, true);
    writeTestAttribute(input, "minecraft:movement", 0.1f, true);
    ByteBuffer expected;
    expected.writeUnsignedVarInt64(target);
    expected.writeUnsignedVarInt(6);
    writeTestAttribute(expected, "minecraft:health", 1);
    for (auto* packet : {&input, &expected}) {
        writeTestAttribute(*packet, "minecraft:player.hunger", 13);
        writeTestAttribute(*packet, "minecraft:player.level", 9);
        writeTestAttribute(*packet, "minecraft:player.experience", 0.75f);
        writeTestAttribute(*packet, "minecraft:absorption", 4);
        writeTestAttribute(*packet, "minecraft:player.saturation", 2.5f);
        packet->writeUnsignedVarInt64(tick);
    }
    EXPECT_EQ(rewriteHudUpdateAttributesPacket(input.view(), target).value(), expected.mBuffer);
    for (size_t n = 0; n < input.view().size(); ++n) {
        EXPECT_FALSE(rewriteHudUpdateAttributesPacket(input.view().substr(0, n), target).has_value());
    }
    EXPECT_FALSE(rewriteHudUpdateAttributesPacket(input.view(), 0).has_value());
    EXPECT_FALSE(rewriteHudUpdateAttributesPacket(input.mBuffer + '\0', target).has_value());
}

TEST(PacketCodecTest, HealthClampRejectsNonFiniteValuesAndCanBeDisabled) {
    auto health = [](float current) {
        ByteBuffer out;
        out.writeUnsignedVarInt64(42);
        out.writeUnsignedVarInt(1);
        writeTestAttribute(out, "minecraft:health", current);
        out.writeUnsignedVarInt64(0);
        return out.mBuffer;
    };
    EXPECT_FALSE(rewriteHudUpdateAttributesPacket(health(std::numeric_limits<float>::quiet_NaN()), 42).has_value());
    EXPECT_EQ(rewriteHudUpdateAttributesPacket(health(0), 42, false).value(), health(0));
}

std::string
attributeDelta(uint64_t actor, std::string_view name, float value, uint64_t tick = 1, bool modified = false) {
    ByteBuffer out;
    out.writeUnsignedVarInt64(actor);
    out.writeUnsignedVarInt(1);
    writeTestAttribute(out, name, value, modified);
    out.writeUnsignedVarInt64(tick);
    return std::move(out.mBuffer);
}

TEST(PacketCodecTest, HudRestoreCapturesOnlyWrittenFieldsAndKeepsFirstRealZero) {
    ByteBuffer own;
    own.writeUnsignedVarInt64(300);
    own.writeUnsignedVarInt(2);
    writeTestAttribute(own, "minecraft:health", 0, true);
    writeTestAttribute(own, "minecraft:player.level", 12);
    own.writeUnsignedVarInt64(7);
    auto const health = attributeDelta(300, "minecraft:health", 8);
    auto const hunger = attributeDelta(300, "minecraft:player.hunger", 6);
    auto const saved  = extendHudRestorePacket({}, own.view(), health).value();
    EXPECT_EQ(saved, attributeDelta(300, "minecraft:health", 0, 7));
    EXPECT_EQ(extendHudRestorePacket(saved, health, health).value(), saved);

    auto const candidate = extendHudRestorePacket(saved, own.view(), hunger).value();
    ByteBuffer expected;
    expected.writeUnsignedVarInt64(300);
    expected.writeUnsignedVarInt(2);
    writeTestAttribute(expected, "minecraft:health", 0);
    for (float value : {0.f, 20.f, 20.f, 0.f, 20.f, 20.f}) expected.writeFloat(value);
    expected.writeString("minecraft:player.hunger");
    expected.writeUnsignedVarInt(0);
    expected.writeUnsignedVarInt64(7);
    EXPECT_EQ(candidate, expected.mBuffer);
    EXPECT_EQ(extendHudRestorePacket(candidate, hunger, health).value(), candidate);

    // If the write failed, retry from the committed restore packet with the newly observed hunger value.
    ByteBuffer retry;
    retry.writeUnsignedVarInt64(300);
    retry.writeUnsignedVarInt(2);
    writeTestAttribute(retry, "minecraft:health", 0);
    writeTestAttribute(retry, "minecraft:player.hunger", 13);
    retry.writeUnsignedVarInt64(7);
    auto const latest = attributeDelta(300, "minecraft:player.hunger", 13);
    EXPECT_EQ(extendHudRestorePacket(saved, latest, hunger).value(), retry.mBuffer);
}

TEST(PacketCodecTest, HudRestoreWithoutBaselineDefaultsOnlyTheTouchedFieldAndRejectsForeignOwners) {
    auto const health  = attributeDelta(300, "minecraft:health", 8);
    auto const foreign = attributeDelta(301, "minecraft:health", 1);
    auto const restore = extendHudRestorePacket({}, {}, health).value();
    ByteBuffer in(restore);
    EXPECT_EQ(in.getUnsignedVarInt64().value(), 300u);
    EXPECT_EQ(in.getUnsignedVarInt().value(), 1u);
    for (float value : {0.f, 20.f, 20.f, 0.f, 20.f, 20.f}) EXPECT_EQ(in.getFloat().value(), value);
    EXPECT_EQ(in.getString(64).value(), "minecraft:health");
    EXPECT_EQ(in.getUnsignedVarInt().value(), 0u);
    EXPECT_EQ(in.getUnsignedVarInt64().value(), 0u);
    EXPECT_EQ(in.mReadPointer, restore.size());
    EXPECT_FALSE(extendHudRestorePacket(restore, {}, foreign).has_value());
    EXPECT_FALSE(extendHudRestorePacket({}, foreign, health).has_value());
    EXPECT_FALSE(extendHudRestorePacket(restore, {}, {}).has_value());
}

TEST(PacketCodecTest, Merges117RecordedAttributesWithoutDroppingOtherRecordsOrModifiers) {
    constexpr auto id       = PacketIds::UpdateAttributes;
    constexpr auto actor    = kRecordedPlayerRuntimeId;
    auto           snapshot = [](uint64_t runtime, float hunger, float movement, uint64_t tick, bool hudOnly) {
        ByteBuffer out;
        out.writeUnsignedVarInt64(runtime);
        out.writeUnsignedVarInt(hudOnly ? 6 : 117);
        writeTestAttribute(out, "minecraft:health", 7, !hudOnly);
        if (!hudOnly) {
            for (int i = 0; i < 110; ++i) writeTestAttribute(out, "test:custom_" + std::to_string(i), 0);
            writeTestAttribute(out, "minecraft:movement", movement, true);
        }
        writeTestAttribute(out, "minecraft:absorption", 4);
        writeTestAttribute(out, "minecraft:player.hunger", hunger);
        writeTestAttribute(out, "minecraft:player.saturation", 2.5f);
        writeTestAttribute(out, "minecraft:player.level", 9);
        writeTestAttribute(out, "minecraft:player.experience", 0.75f);
        out.writeUnsignedVarInt64(tick);
        return std::move(out.mBuffer);
    };
    ActorEquipmentCache cache;
    observeActorEquipment(cache, id, snapshot(actor, 20, 0.1f, 0, false));
    observeActorEquipment(cache, id, attributeDelta(actor, "minecraft:movement", 0.2f, 42, true));
    EXPECT_EQ(cache.at({id, actor}).payload, snapshot(actor, 20, 0.2f, 42, false));
    observeActorEquipment(cache, id, attributeDelta(actor, "minecraft:player.hunger", 13, 43));
    auto const& merged = cache.at({id, actor}).payload;
    EXPECT_EQ(merged, snapshot(actor, 13, 0.2f, 43, false));
    EXPECT_EQ(rewriteHudUpdateAttributesPacket(merged, 300).value(), snapshot(300, 13, 0, 43, true));
}

TEST(PacketCodecTest, Deduplicates117RecordsTo14NamesBeforeHudRewriteAndDeltaMerge) {
    constexpr auto id       = PacketIds::UpdateAttributes;
    constexpr auto actor    = kRecordedPlayerRuntimeId;
    auto           snapshot = [](uint32_t count, float hunger, uint64_t tick) {
        ByteBuffer out;
        out.writeUnsignedVarInt64(count == 6 ? 300 : kRecordedPlayerRuntimeId);
        out.writeUnsignedVarInt(count);
        writeTestAttribute(out, "minecraft:health", 7);
        if (count != 6) writeTestAttribute(out, "minecraft:movement", 0.1f);
        writeTestAttribute(out, "minecraft:absorption", 4);
        if (count != 6) {
            writeTestAttribute(out, "minecraft:attack_damage", 1);
            writeTestAttribute(out, "minecraft:knockback_resistance", 0);
            writeTestAttribute(out, "minecraft:follow_range", 16);
            writeTestAttribute(out, "minecraft:luck", 0);
            writeTestAttribute(out, "minecraft:underwater_movement", 0.02f);
            writeTestAttribute(out, "minecraft:lava_movement", 0.02f);
        }
        if (count == 117) {
            // Record ten repeats health. The remaining distinct names follow 103 identical repeats.
            for (int i = 0; i < 8; ++i) writeTestAttribute(out, "minecraft:health", 7);
            for (int i = 0; i < 95; ++i) writeTestAttribute(out, "minecraft:attack_damage", 1);
        }
        writeTestAttribute(out, "minecraft:player.hunger", hunger);
        writeTestAttribute(out, "minecraft:player.saturation", 2.5f);
        writeTestAttribute(out, "minecraft:player.level", 9);
        writeTestAttribute(out, "minecraft:player.experience", 0.75f);
        if (count != 6) writeTestAttribute(out, "minecraft:player.exhaustion", 0);
        out.writeUnsignedVarInt64(tick);
        return std::move(out.mBuffer);
    };
    auto const input = snapshot(117, 20, 0);
    ASSERT_EQ(input.size(), 5687u);
    EXPECT_EQ(rewriteHudUpdateAttributesPacket(input, 300).value(), snapshot(6, 20, 0));
    ActorEquipmentCache cache;
    observeActorEquipment(cache, id, input);
    EXPECT_EQ(cache.at({id, actor}).payload, snapshot(14, 20, 0));
    // Exercise the parser's compact index directly against a previously cached uncollapsed snapshot.
    cache.at({id, actor}).payload = input;
    observeActorEquipment(cache, id, attributeDelta(actor, "minecraft:player.hunger", 13, 43));
    auto const& merged = cache.at({id, actor}).payload;
    EXPECT_EQ(merged, snapshot(14, 13, 43));
    EXPECT_EQ(rewriteHudUpdateAttributesPacket(merged, 300).value(), snapshot(6, 13, 43));
    observeActorEquipment(cache, id, snapshot(117, 8, 44));
    EXPECT_EQ(cache.at({id, actor}).payload, snapshot(14, 8, 44));
}

namespace equipment {

constexpr auto root = std::string_view("\xff\xff\x01\x0a\x01\0R", 7);
constexpr auto map  = std::string_view("\x04\x08\0map_uuid\x08\x07\x06\x05\x04\x03\x02\x81", 19);
constexpr auto end  = std::string_view("\0", 1);

std::string packet(std::string_view data, bool includeNetId = false, int32_t itemId = 358) {
    ByteBuffer out;
    out.writeUnsignedVarInt64(0x100000001ULL);
    out.writeVarInt(itemId);
    out.writeByte(1);
    out.writeByte(0);
    out.writeUnsignedVarInt(257);
    out.writeBool(includeNetId);
    if (includeNetId) out.writeVarInt(1234);
    out.writeVarInt(-321);
    out.writeString(data);
    return out.mBuffer;
}

TEST(PacketCodecTest, EquipmentMapIdSkipsOtherTagsWithAndWithoutNetId) {
    std::string data(root);
    data += std::string_view("\x01\0\0\x01\x02\0\0\0\0\x03\0\0\0\0\0\0", 16);
    data += std::string_view("\x05\0\0\0\0\0\0\x06\0\0\0\0\0\0\0\0\0\0", 18);
    data += std::string_view("\x07\0\0\x02\0\0\0xy\x08\0\0\x03\0abc", 17);
    data += std::string_view("\x09\0\0\x0a\x01\0\0\0", 8); // One compound with a different nested ID.
    data += std::string_view("\x04\x08\0map_uuid\x01\0\0\0\0\0\0\0\0", 20);
    data += std::string_view("\x0b\0\0\x01\0\0\0\0\0\0\0", 11);
    data += std::string_view("\x0c\0\0\x01\0\0\0\0\0\0\0\0\0\0\0", 15);
    data += map;
    data += end;
    for (bool includeNetId : {false, true}) {
        auto const id = readEquipmentMapId(packet(data, includeNetId));
        ASSERT_TRUE(id.has_value());
        EXPECT_EQ(*id, -0x7efdfcfbfaf9f8f8LL);
    }
}

TEST(PacketCodecTest, EquipmentMapIdRejectsAirAndEmptyUserData) {
    std::string data(root);
    data += map;
    data += end;
    EXPECT_FALSE(readEquipmentMapId(packet(data, false, 0)).has_value());
    EXPECT_FALSE(readEquipmentMapId(packet("")).has_value());
}

TEST(PacketCodecTest, EquipmentMapIdRequiresTopLevelLong) {
    std::string data(root);
    data += std::string_view("\x0a\0\0", 3);
    data += map;
    data += end;
    data += std::string_view("\x03\x08\0map_uuid\x01\0\0\0", 15);
    data += end;
    EXPECT_FALSE(readEquipmentMapId(packet(data)).has_value());
    EXPECT_FALSE(readEquipmentMapId(packet(std::string(root).append(end))).has_value());
}

TEST(PacketCodecTest, EquipmentMapIdRejectsTruncatedMalformedAndDeepData) {
    std::string data(root);
    data += map;
    data += end;
    auto const full = packet(data, true);
    for (size_t n = 0; n < full.size(); ++n) {
        EXPECT_FALSE(readEquipmentMapId(std::string_view(full).substr(0, n)).has_value());
    }
    auto shortData = packet(std::string_view(data).substr(0, data.size() - 2));
    shortData += std::string_view("\x81\0", 2); // Slot bytes must not complete the truncated Long.
    EXPECT_FALSE(readEquipmentMapId(shortData).has_value());
    for (size_t index : {0u, 2u, 3u, 4u}) {
        auto bad = data;
        bad[index] = 42;
        EXPECT_FALSE(readEquipmentMapId(packet(bad)).has_value());
    }
    for (auto prefix : {
             std::string_view("\x0d\0\0", 3),
             std::string_view("\x0c\0\0\xff\xff\xff\x7f", 7),
             std::string_view("\x09\0\0\x01\xff\xff\xff\xff", 8),
         }) {
        std::string bad(root);
        bad += prefix;
        bad += map;
        bad += end;
        EXPECT_FALSE(readEquipmentMapId(packet(bad)).has_value());
    }
    for (unsigned depth : {16u, 17u}) {
        std::string nested(root);
        for (unsigned i = 0; i < depth; ++i) nested += std::string_view("\x0a\0\0", 3);
        nested.append(depth, '\0');
        nested += map;
        nested += end;
        EXPECT_EQ(readEquipmentMapId(packet(nested)).has_value(), depth == 16);
    }
}
} // namespace equipment

TEST(PacketCodecTest, IndependentDeltasStayIsolatedAcrossRemovalRespawnAndSnapshotRecreation) {
    constexpr auto      id = PacketIds::UpdateAttributes;
    ActorEquipmentCache cache;
    auto const          health = attributeDelta(42, "minecraft:health", 0);
    auto const          hunger = attributeDelta(42, "minecraft:player.hunger", 10);
    auto const          other  = attributeDelta(7, "minecraft:player.level", 3);
    observeActorEquipment(cache, id, health);
    observeActorEquipment(cache, id, other);
    observeActorEquipment(cache, id, hunger);
    ByteBuffer expected;
    expected.writeUnsignedVarInt64(42);
    expected.writeUnsignedVarInt(2);
    writeTestAttribute(expected, "minecraft:health", 0);
    writeTestAttribute(expected, "minecraft:player.hunger", 10);
    expected.writeUnsignedVarInt64(1);
    EXPECT_EQ(cache.at({id, 42}).payload, expected.mBuffer);
    observeActorEquipment(cache, PacketIds::RemoveActor, encodeRemoveActor(7), {-55, 42});
    EXPECT_EQ(cache.size(), 2u);
    observeActorEquipment(cache, PacketIds::RemoveActor, encodeRemoveActor(-55), {-55, 42});
    EXPECT_FALSE(cache.contains({id, 42}));
    observeActorEquipment(cache, id, hunger);
    EXPECT_EQ(cache.at({id, 42}).payload, hunger);
    ByteBuffer respawn;
    for (int i = 0; i < 3; ++i) respawn.writeFloat(0);
    respawn.writeByte(1);
    respawn.writeUnsignedVarInt64(42);
    observeActorEquipment(cache, PacketIds::Respawn, respawn.view());
    EXPECT_FALSE(cache.contains({id, 42}));
    observeActorEquipment(cache, id, health);
    MinimalAddPlayerSpec spawn;
    spawn.runtimeId = 42;
    observeActorEquipment(cache, PacketIds::AddPlayer, encodeMinimalAddPlayer(spawn));
    EXPECT_FALSE(cache.contains({id, 42}));
    EXPECT_EQ(cache.at({id, 7}).payload, other);
}

TEST(PacketCodecTest, MalformedAttributeDeltasNeverReplaceValidCacheEntries) {
    constexpr auto      id = PacketIds::UpdateAttributes;
    ActorEquipmentCache cache;
    auto const          original = attributeDelta(42, "minecraft:health", 7);
    observeActorEquipment(cache, id, original);
    auto reject = [&](std::string const& bad) {
        EXPECT_FALSE(rewriteHudUpdateAttributesPacket(bad, 300).has_value());
        observeActorEquipment(cache, id, bad);
        EXPECT_EQ(cache.size(), 1u);
        EXPECT_EQ(cache.at({id, 42}).payload, original);
    };
    reject(attributeDelta(0, "minecraft:health", 4));
    reject(attributeDelta(UINT64_MAX, "minecraft:health", 4));
    reject(attributeDelta(42, "minecraft:movement", std::numeric_limits<float>::infinity()));
    reject(attributeDelta(42, "minecraft:health", 41));
    reject(attributeDelta(42, std::string(257, 'x'), 1));
    reject(original + '\0');
    reject(original.substr(0, original.size() - 1));
    reject(std::string(256 * 1024 + 1, 'x'));
    auto bad             = attributeDelta(42, "minecraft:health", 8, 1, true);
    bad[bad.size() - 10] = '\x7f'; // Invalid modifier operation.
    reject(bad);
    bad = attributeDelta(42, "minecraft:health", 8, 1, true);
    bad.replace(bad.size() - 14, 4, "\x00\x00\xc0\x7f", 4); // NaN modifier amount.
    reject(bad);
    for (bool modified : {false, true}) {
        ByteBuffer conflict;
        conflict.writeUnsignedVarInt64(42);
        conflict.writeUnsignedVarInt(2);
        writeTestAttribute(conflict, "minecraft:health", 7);
        writeTestAttribute(conflict, "minecraft:health", modified ? 7 : 8, modified);
        conflict.writeUnsignedVarInt64(1);
        reject(conflict.mBuffer); // Same name, different value or modifiers.
    }
    EXPECT_FALSE(rewriteHudUpdateAttributesPacket(original, UINT64_MAX).has_value());
    ByteBuffer tooMany;
    tooMany.writeUnsignedVarInt64(42);
    tooMany.writeUnsignedVarInt(1025);
    for (int i = 0; i < 1025; ++i) writeTestAttribute(tooMany, std::to_string(i), 0);
    tooMany.writeUnsignedVarInt64(0);
    reject(tooMany.mBuffer);
    for (uint64_t actor = 1; actor <= 257; ++actor)
        observeActorEquipment(cache, id, attributeDelta(actor, "minecraft:health", 8));
    EXPECT_EQ(cache.size(), 256u);
    EXPECT_FALSE(cache.contains({id, 257}));
    observeActorEquipment(cache, id, original);
    EXPECT_EQ(cache.at({id, 42}).payload, original);
    cache.at({id, 7}).payload = original; // Mismatched source must never be merged into another actor's packet.
    auto const level          = attributeDelta(7, "minecraft:player.level", 2);
    observeActorEquipment(cache, id, level);
    EXPECT_EQ(cache.at({id, 7}).payload, level);
}

TEST(PacketCodecTest, RejectsNonHudOnlyAndMalformedDiscardedModifiers) {
    ByteBuffer input;
    input.writeUnsignedVarInt64(1);
    input.writeUnsignedVarInt(1);
    writeTestAttribute(input, "minecraft:movement", 0.1f);
    input.writeUnsignedVarInt64(0);
    EXPECT_FALSE(rewriteHudUpdateAttributesPacket(input.view(), 2).has_value());

    input.clear();
    input.writeUnsignedVarInt64(1);
    input.writeUnsignedVarInt(2);
    writeTestAttribute(input, "minecraft:health", 15);
    writeTestAttribute(input, "minecraft:movement", 0.1f, true);
    input.mBuffer.back() = '\x02'; // Invalid serializable flag on the discarded attribute.
    input.writeUnsignedVarInt64(0);
    EXPECT_FALSE(rewriteHudUpdateAttributesPacket(input.view(), 2).has_value());
}

TEST(PacketCodecTest, DefaultHudAttributesRoundTripWithVanillaValues) {
    auto const packet = encodeDefaultHudUpdateAttributesPacket(300);
    ByteBuffer in(packet);
    EXPECT_EQ(in.getUnsignedVarInt64().value(), 300u);
    EXPECT_EQ(in.getUnsignedVarInt().value(), 6u);
    auto check = [&](std::string_view name, float maximum, float current) {
        for (int i = 0; i < 2; ++i) {
            EXPECT_EQ(in.getFloat().value(), 0.0f);
            EXPECT_EQ(in.getFloat().value(), maximum);
            EXPECT_EQ(in.getFloat().value(), current);
        }
        EXPECT_EQ(in.getString(64).value(), name);
        EXPECT_EQ(in.getUnsignedVarInt().value(), 0u);
    };
    check("minecraft:health", 20, 20);
    check("minecraft:absorption", 16, 0);
    check("minecraft:player.hunger", 20, 20);
    check("minecraft:player.saturation", 20, 5);
    check("minecraft:player.level", 24791, 0);
    check("minecraft:player.experience", 1, 0);
    EXPECT_EQ(in.getUnsignedVarInt64().value(), 0u);
    EXPECT_EQ(in.mReadPointer, packet.size());
    EXPECT_EQ(rewriteHudUpdateAttributesPacket(packet, 300).value(), packet);
}

TEST(PacketCodecTest, MinimalAddPlayerWritesExplicitGameType) {
    MinimalAddPlayerSpec spec{.name = "A", .runtimeId = 1};
    // UUID, name, runtime ID, empty platform ID, nine floats and an empty held item.
    constexpr size_t modeOffset = 16 + 2 + 1 + 1 + 9 * 4 + 8;
    for (int32_t mode : {-1, 5, 0, 1, 2, 6}) {
        spec.gameType    = mode;
        auto const bytes = encodeMinimalAddPlayer(spec);
        ASSERT_TRUE(bytes.size() > modeOffset);
        EXPECT_EQ(static_cast<uint8_t>(bytes[modeOffset]), (mode == -1 || mode == 5) ? 0 : mode * 2);
    }
}

TEST(PacketCodecTest, EncodesAndParsesMinimalAddPlayer) {
    MinimalAddPlayerSpec const spec{
        .uuid      = kAliceUuid,
        .name      = "Alice",
        .runtimeId = 7777ULL,
        .uniqueId  = -7777,
        .x         = 10.5f,
        .y         = 72.0f,
        .z         = -20.25f,
        .pitch     = 12.0f,
        .yaw       = -45.0f,
        .headYaw   = -40.0f,
        .gameType  = 2,
    };
    auto const encoded = encodeMinimalAddPlayer(spec);
    auto const parsed  = parseAddPlayerHeader(encoded);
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
    EXPECT_FALSE(parseAddPlayerHeader(encoded.substr(0, 16)).has_value());
}

TEST(PacketCodecTest, Encodes12660MinimalAddPlayerWithZeroPropertyBlock) {
    MinimalAddPlayerSpec const spec2660{
        .name    = "Alex",
        .x       = -526.24f,
        .y       = 63.0f,
        .z       = -125.23f,
        .pitch   = 5.0f,
        .yaw     = 120.0f,
        .headYaw = 120.0f,
    };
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

TEST(PacketCodecTest, ParsesAndRemapsPlayerListAddEntries) {
    game::fake::ScopedFakeContext ctx;
    auto const native = game::fake::nativeRemap(ctx);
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

        std::vector<PlayerListEntrySummary> entries;
        ASSERT_TRUE(parsePlayerListEntries(plBuf.view(), entries));
        ASSERT_EQ(entries.size(), 1u);
        EXPECT_FALSE(entries[0].isRemove);
        EXPECT_TRUE(entries[0].uuid == kAliceUuid);
        EXPECT_EQ(entries[0].uniqueId, 1001);
        EXPECT_EQ(entries[0].name, "Alice");

        LocalPlayerRemapSpec const matchSpec{
            .sourceUniqueId = int64_t{1001},
            .sourceUuid     = kAliceUuid,
            .targetUniqueId = kRecordedPlayerUniqueId,
            .targetUuid     = kSyntheticRecordedPlayerUuid,
        };
        auto const remapped = remapLocalPlayerPacket(PacketIds::PlayerList, plBuf.view(), matchSpec, {}, native);
        if (count > 1) {
            // The fixture contains only the first header. Do not rewrite an incomplete roster.
            EXPECT_EQ(remapped.status, LocalPlayerRemapStatus::Unsupported);
            EXPECT_TRUE(remapped.payload.empty());
            return;
        }
        ASSERT_EQ(remapped.status, LocalPlayerRemapStatus::Remapped);
        ASSERT_TRUE(remapped.remapped());
        EXPECT_FALSE(remapped.failed());
        std::vector<PlayerListEntrySummary> remappedEntries;
        ASSERT_TRUE(parsePlayerListEntries(remapped.payload, remappedEntries));
        ASSERT_EQ(remappedEntries.size(), 1u);
        EXPECT_FALSE(remappedEntries[0].isRemove);
        EXPECT_TRUE(remappedEntries[0].uuid == kSyntheticRecordedPlayerUuid);
        EXPECT_EQ(remappedEntries[0].uniqueId, kRecordedPlayerUniqueId);
        EXPECT_EQ(remappedEntries[0].name, "Alice");

        std::string_view const remappedSv(remapped.payload);
        ASSERT_GE(remappedSv.size(), skinTail.size());
        EXPECT_EQ(remappedSv.substr(remappedSv.size() - skinTail.size()), skinTail);

        LocalPlayerRemapSpec const mismatchSpec{
            .sourceUniqueId = int64_t{-999},
            .targetUniqueId = kRecordedPlayerUniqueId,
            .targetUuid     = kSyntheticRecordedPlayerUuid,
        };
        auto const mismatched = remapLocalPlayerPacket(PacketIds::PlayerList, plBuf.view(), mismatchSpec, {}, native);
        EXPECT_EQ(mismatched.status, LocalPlayerRemapStatus::NotMatched);
        EXPECT_FALSE(mismatched.remapped());
        EXPECT_FALSE(mismatched.failed());

        LocalPlayerRemapSpec const emptySourceSpec{
            .targetUniqueId = kRecordedPlayerUniqueId,
            .targetUuid     = kSyntheticRecordedPlayerUuid,
        };
        auto const emptySource = remapLocalPlayerPacket(PacketIds::PlayerList, plBuf.view(), emptySourceSpec);
        EXPECT_EQ(emptySource.status, LocalPlayerRemapStatus::SourceUnresolved);
        EXPECT_TRUE(emptySource.sourceUnresolved());
        EXPECT_FALSE(emptySource.remapped());
        EXPECT_FALSE(emptySource.failed());
    };

    verifyPlayerListAddAndRemap(true, 1u);
    verifyPlayerListAddAndRemap(true, 2u);
    verifyPlayerListAddAndRemap(false, 1u);
}

TEST(PacketCodecTest, RemapsLocalPlayerPacketsAndPreservesSkinPayload) {
    game::fake::ScopedFakeContext ctx;
    auto const native = game::fake::nativeRemap(ctx);
    std::string const tail{"\xaa\xbb\xcc\xdd", 4};

    // PlayerSkin: UUID, empty skin ID, then opaque skin data.
    ByteBuffer skinBuf;
    skinBuf.write(kAliceUuid.data(), kAliceUuid.size());
    skinBuf.writeByte(0u);
    skinBuf.write(tail.data(), tail.size());

    LocalPlayerRemapSpec const uuidSpec{
        .sourceUuid = kAliceUuid,
        .targetUuid = kSyntheticRecordedPlayerUuid,
    };
    auto const remappedSkin = remapLocalPlayerPacket(PacketIds::PlayerSkin, skinBuf.view(), uuidSpec, {}, native);
    ASSERT_EQ(remappedSkin.status, LocalPlayerRemapStatus::Remapped);
    ASSERT_EQ(remappedSkin.payload.size(), skinBuf.view().size());
    EXPECT_EQ(
        std::string_view(remappedSkin.payload).substr(0, 16),
        std::string_view(reinterpret_cast<char const*>(kSyntheticRecordedPlayerUuid.data()), 16)
    );
    EXPECT_EQ(remappedSkin.payload[16], '\0');
    EXPECT_EQ(std::string_view(remappedSkin.payload).substr(17), tail);

    LocalPlayerRemapSpec const uniqueOnlySpec{
        .sourceUniqueId = int64_t{1001},
        .targetUniqueId = kRecordedPlayerUniqueId,
    };
    auto const skinNoSource = remapLocalPlayerPacket(PacketIds::PlayerSkin, skinBuf.view(), uniqueOnlySpec);
    EXPECT_EQ(skinNoSource.status, LocalPlayerRemapStatus::SourceUnresolved);

    LocalPlayerRemapSpec const mismatchUuidSpec{
        .sourceUuid = kSyntheticRecordedPlayerUuid,
        .targetUuid = kAliceUuid,
    };
    auto const skinMismatch = remapLocalPlayerPacket(PacketIds::PlayerSkin, skinBuf.view(), mismatchUuidSpec, {}, native);
    EXPECT_EQ(skinMismatch.status, LocalPlayerRemapStatus::NotMatched);

    // RemoveActor consists solely of the signed unique ID.
    ByteBuffer removeBuf;
    removeBuf.writeVarInt64(1001);
    auto const remappedRemove = remapLocalPlayerPacket(PacketIds::RemoveActor, removeBuf.view(), uniqueOnlySpec);
    ASSERT_EQ(remappedRemove.status, LocalPlayerRemapStatus::Remapped);
    ByteBuffer checkRemove(remappedRemove.payload);
    EXPECT_EQ(checkRemove.getVarInt64().value(), kRecordedPlayerUniqueId);
    EXPECT_EQ(checkRemove.mReadPointer, remappedRemove.payload.size());
    auto const removeMismatch = remapLocalPlayerPacket(PacketIds::RemoveActor, removeBuf.view(), uuidSpec);
    EXPECT_EQ(removeMismatch.status, LocalPlayerRemapStatus::SourceUnresolved);

    // PlayerAction: runtime ID, action, two block positions and face.
    ByteBuffer actionBuf;
    actionBuf.writeUnsignedVarInt64(2002);
    auto const actionOffset = actionBuf.view().size();
    actionBuf.writeVarInt(0);
    for (int x : {-1, -2}) {
        actionBuf.writeVarInt(x);
        actionBuf.writeUnsignedVarInt(64);
        actionBuf.writeVarInt(5);
    }
    actionBuf.writeVarInt(1);
    LocalPlayerRemapSpec const runtimeSpec{
        .sourceRuntimeId = uint64_t{2002},
        .targetRuntimeId = kRecordedPlayerRuntimeId,
    };
    auto const remappedAction = remapLocalPlayerPacket(PacketIds::PlayerAction, actionBuf.view(), runtimeSpec);
    ASSERT_EQ(remappedAction.status, LocalPlayerRemapStatus::Remapped);
    ByteBuffer checkAction(remappedAction.payload);
    EXPECT_EQ(checkAction.getUnsignedVarInt64().value(), kRecordedPlayerRuntimeId);
    EXPECT_EQ(remappedAction.payload.substr(checkAction.mReadPointer), actionBuf.view().substr(actionOffset));
    auto const actionMismatch = remapLocalPlayerPacket(PacketIds::PlayerAction, actionBuf.view(), uniqueOnlySpec);
    EXPECT_EQ(actionMismatch.status, LocalPlayerRemapStatus::SourceUnresolved);

    // Truncated or malformed payloads report Failed.
    auto const emptyRemove = remapLocalPlayerPacket(PacketIds::RemoveActor, {}, uniqueOnlySpec);
    EXPECT_EQ(emptyRemove.status, LocalPlayerRemapStatus::Failed);
    EXPECT_TRUE(emptyRemove.failed());
    auto const shortSkin = remapLocalPlayerPacket(PacketIds::PlayerSkin, skinBuf.view().substr(0, 16), uuidSpec, {}, native);
    EXPECT_EQ(shortSkin.status, LocalPlayerRemapStatus::Failed);
    auto const truncatedAction =
        remapLocalPlayerPacket(PacketIds::PlayerAction, std::string_view{"\x80", 1}, runtimeSpec);
    EXPECT_EQ(truncatedAction.status, LocalPlayerRemapStatus::Failed);
    auto const badList =
        remapLocalPlayerPacket(PacketIds::PlayerList, std::string_view{"\x01\x02", 2}, uniqueOnlySpec, {}, native);
    EXPECT_EQ(badList.status, LocalPlayerRemapStatus::Failed);

    // Even recognizable scoreboard actions require the native codec.
    for (char action : {0, 1, 2}) {
        auto result = remapLocalPlayerPacket(PacketIds::SetScoreboardIdentity, std::string(1, action), uniqueOnlySpec);
        EXPECT_EQ(result.status, LocalPlayerRemapStatus::Unsupported);
        EXPECT_TRUE(result.payload.empty());
    }
}

TEST(PacketCodecTest, ParsesCerealAndLegacyPlayerListRemoveEntries) {
    {
        ByteBuffer remCereal;
        remCereal.writeUnsignedVarInt(1u);
        remCereal.writeByte(0u);
        remCereal.writeByte(1u);
        remCereal.write(kAliceUuid.data(), kAliceUuid.size());
        std::vector<PlayerListEntrySummary> parsedRemCereal;
        ASSERT_TRUE(parsePlayerListEntries(remCereal.view(), parsedRemCereal));
        ASSERT_EQ(parsedRemCereal.size(), 1u);
        EXPECT_TRUE(parsedRemCereal[0].isRemove);
        EXPECT_TRUE(parsedRemCereal[0].uuid == kAliceUuid);
    }
    {
        ByteBuffer remLegacy;
        remLegacy.writeByte(1u);
        remLegacy.writeUnsignedVarInt(1u);
        remLegacy.write(kAliceUuid.data(), kAliceUuid.size());
        std::vector<PlayerListEntrySummary> parsedRemLegacy;
        ASSERT_TRUE(parsePlayerListEntries(remLegacy.view(), parsedRemLegacy));
        ASSERT_EQ(parsedRemLegacy.size(), 1u);
        EXPECT_TRUE(parsedRemLegacy[0].isRemove);
        EXPECT_TRUE(parsedRemLegacy[0].uuid == kAliceUuid);
    }
}

TEST(PacketCodecTest, EncodesMovePlayerWithTeleportData) {
    MovePlayerSpec const spec{
        .runtimeId = kRecordedPlayerRuntimeId,
        .x         = 1.0f,
        .y         = 65.5f,
        .z         = -3.0f,
        .pitch     = 10.0f,
        .yaw       = 90.0f,
        .headYaw   = 95.0f,
        .onGround  = true,
        .tick      = 42ULL,
        .teleport  = true,
    };
    auto const movePlayerBytes = encodeMovePlayer(spec);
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

TEST(PacketCodecTest, EncodesMovePlayerWithoutTeleport) {
    MovePlayerSpec const spec{
        .runtimeId = kRecordedPlayerRuntimeId,
        .onGround  = true,
        .tick      = 42ULL,
        .teleport  = false,
    };
    auto const moveNoTp = encodeMovePlayer(spec);
    ByteBuffer buf(moveNoTp);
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
    EXPECT_EQ(buf.mReadPointer, moveNoTp.size());
}

TEST(PacketCodecTest, EncodesMoveAbsoluteActor) {
    MoveAbsoluteActorSpec const spec{
        .runtimeId = 6001ULL,
        .x         = 4.0f,
        .y         = 68.0f,
        .z         = 9.0f,
        .yaw       = 90.0f,
        .headYaw   = 180.0f,
        .onGround  = true,
        .teleport  = false,
    };
    auto const moveActorBytes = encodeMoveAbsoluteActor(spec);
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
    std::string_view    name,
    bool                editable,
    GameRuleType type,
    std::uint8_t        boolByte  = 0,
    std::uint32_t       intBits   = 0,
    float               floatBits = 0.0f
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

TEST(PacketCodecTest, ParsesAndEncodesGameRulesChanged) {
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

TEST(PacketCodecTest, RejectsUnknownGameRuleValueEncoding) {
    ByteBuffer rules;
    rules.writeUnsignedVarInt(1u);
    rules.writeString("doFireTick");
    rules.writeBool(true);
    rules.writeUnsignedVarInt(4u);
    rules.writeByte(1u);
    EXPECT_FALSE(parseGameRulesChanged(rules.view()).has_value());
}

TEST(PacketCodecTest, SkipsUnknownGameRuleTypeAndWritesExactCount) {
    GameRuleEntry validBool;
    validBool.name      = "keepInventory";
    validBool.editable  = true;
    validBool.type      = GameRuleType::Bool;
    validBool.boolValue = true;

    GameRuleEntry unknownRule;
    unknownRule.name     = "unknownRule";
    unknownRule.editable = false;
    unknownRule.type     = static_cast<GameRuleType>(99);

    GameRuleEntry validInt;
    validInt.name     = "randomtickspeed";
    validInt.editable = false;
    validInt.type     = GameRuleType::Int;
    validInt.intBits  = 3u;

    std::vector<GameRuleEntry> const rules{validBool, unknownRule, validInt};
    std::string const                       encoded = encodeGameRulesChanged(rules);
    auto const                              parsed  = parseGameRulesChanged(encoded);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->rules.size(), 2u);
    EXPECT_EQ(parsed->rules[0].name, "keepInventory");
    EXPECT_TRUE(parsed->rules[0].editable);
    EXPECT_EQ(parsed->rules[0].type, GameRuleType::Bool);
    EXPECT_TRUE(parsed->rules[0].boolValue);
    EXPECT_EQ(parsed->rules[1].name, "randomtickspeed");
    EXPECT_FALSE(parsed->rules[1].editable);
    EXPECT_EQ(parsed->rules[1].type, GameRuleType::Int);
    EXPECT_EQ(parsed->rules[1].intBits, 3u);
}

// --- SubChunk codec tests ---

TEST(SubChunkCodecTest, PersistentColumnUsesTargetLevelChunkLayoutWithoutEmptySubChunkPacket) {
    format::PersistentChunkColumn const
        column{.chunkX = -65, .chunkZ = 130, .dimensionId = 2, .biomesAndBorders = std::string("a\0b", 3)};
    // Zigzag X/Z/dimension, zero count, present limit -1, cache off, empty metadata, length-prefixed biomes.
    std::string const sevenFields(
        "\x81\x01\x84\x02\x04\x00\x01\x01\x00\x00\x03"
        "a\0b",
        14
    );
    auto const packets = encodePersistentChunkPackets(column);
    EXPECT_EQ(packets.levelChunkPayload, sevenFields + '\0');
    EXPECT_TRUE(packets.subChunkPayload.empty());
}

TEST(PacketCodecTest, ExtractsChunkDimensionsAndRejectsInvalidPackets) {
    format::PersistentChunkColumn const column{
        .chunkX      = -65,
        .chunkZ      = 130,
        .dimensionId = 2,
        .subChunks   = {{.allAir = true}},
    };
    auto const  packets = encodePersistentChunkPackets(column);
    EXPECT_EQ(extractPacketDimension(PacketIds::FullChunkData, packets.levelChunkPayload), column.dimensionId);
    EXPECT_EQ(extractPacketDimension(PacketIds::SubChunkPacket, packets.subChunkPayload), column.dimensionId);
    EXPECT_FALSE(extractPacketDimension(PacketIds::FullChunkData, "\x80").has_value());
    EXPECT_FALSE(extractPacketDimension(PacketIds::SubChunkPacket, std::string_view{"\0", 1}).has_value());
    EXPECT_FALSE(extractPacketDimension(PacketIds::SubChunkRequestPacket, packets.subChunkPayload).has_value());
}

TEST(SubChunkCodecTest, LevelChunkAdaptsOnlyWhenClientBiomeUpdateLayoutChanges) {
    format::PersistentChunkColumn const
               column{.chunkX = -65, .chunkZ = 130, .dimensionId = 2, .biomesAndBorders = std::string("a\0b", 3)};
    auto const modern = encodePersistentChunkPackets(column).levelChunkPayload;
    ASSERT_FALSE(modern.empty());
    auto const legacy = modern.substr(0, modern.size() - 1u);
    EXPECT_EQ(adaptLevelChunkClientBiomeUpdate(modern, false), legacy);
    EXPECT_EQ(adaptLevelChunkClientBiomeUpdate(legacy, true), modern);
    EXPECT_FALSE(adaptLevelChunkClientBiomeUpdate(legacy, false).has_value());
    EXPECT_FALSE(adaptLevelChunkClientBiomeUpdate(modern, true).has_value());
}

TEST(SubChunkCodecTest, LevelChunkChecksCacheHashesAndDataWithoutLimit) {
    format::ByteBuffer buf;
    buf.writeVarInt(1);
    buf.writeVarInt(-2);
    buf.writeVarInt(0);
    buf.writeUnsignedVarInt(3u);
    buf.writeByte(0u); // No limit
    buf.writeByte(1u); // CacheEnabled
    buf.writeUnsignedVarInt(2u);
    buf.writeUnsignedInt64(0x0123456789abcdefULL);
    buf.writeUnsignedInt64(0xfedcba9876543210ULL);
    buf.writeString(std::string(130, '\0'));
    std::string const legacy(buf.view());
    EXPECT_EQ(adaptLevelChunkClientBiomeUpdate(legacy + '\x01', false), legacy);
    EXPECT_EQ(adaptLevelChunkClientBiomeUpdate(legacy, true), legacy + '\0');

    for (std::size_t size = 0; size < legacy.size(); ++size) {
        auto const truncated = std::string_view(legacy).substr(0, size);
        EXPECT_FALSE(adaptLevelChunkClientBiomeUpdate(truncated, true).has_value());
        EXPECT_FALSE(adaptLevelChunkClientBiomeUpdate(truncated, false).has_value());
    }
    EXPECT_FALSE(adaptLevelChunkClientBiomeUpdate(legacy + "xx", true).has_value());
    EXPECT_FALSE(adaptLevelChunkClientBiomeUpdate(legacy + "xx", false).has_value());
}

TEST(SubChunkCodecTest, PersistentEntriesPreserveOffsetsAirAndHeightMapRows) {
    std::string heights;
    for (int i = 0; i < 256; ++i) heights.push_back(static_cast<char>(i));
    format::PersistentChunkColumn const column{
        .chunkX           = -33,
        .chunkZ           = 8,
        .dimensionId      = 1,
        .minimumSubChunkY = -4,
        .subChunks        = {
                             {.offsetX = 1, .offsetY = -1, .offsetZ = 2, .serializedSubChunk = std::string("s\0", 2)},
                             {.offsetY = 4, .offsetZ = -3, .allAir = true},
                             {.offsetX = -2, .offsetY = 7, .serializedSubChunk = "m", .heightMapType = 1, .heightMapBytes = heights},
                             },
    };
    auto const                     packets = encodePersistentChunkPackets(column);
    std::vector<SubChunkEntryData> entries;
    ASSERT_TRUE(parseSubChunkPacketEntries(packets.subChunkPayload, entries));
    ASSERT_EQ(entries.size(), 3u);
    EXPECT_TRUE((entries[0].coord == SubChunkCoord{1, -32, -5, 10}));
    EXPECT_TRUE((entries[1].coord == SubChunkCoord{1, -33, 0, 5}));
    EXPECT_TRUE((entries[2].coord == SubChunkCoord{1, -35, 3, 8}));
    EXPECT_EQ(entries[0].result, 1u);
    EXPECT_EQ(entries[0].serializedSubChunk, std::string("s\0", 2));
    EXPECT_EQ(entries[1].result, 6u);
    EXPECT_FALSE(entries[1].serializedSubChunk.has_value());
    EXPECT_EQ(entries[2].result, 1u);
    EXPECT_EQ(entries[2].serializedSubChunk, "m");
    EXPECT_EQ(entries[2].heightMapType, 1u);
    ASSERT_TRUE(entries[2].heightMapData.has_value());
    for (std::size_t i = 0; i < heights.size(); ++i) {
        EXPECT_EQ(static_cast<uint8_t>((*entries[2].heightMapData)[i]), static_cast<uint8_t>(heights[i]));
    }
    for (auto const& entry : entries) {
        EXPECT_EQ(entry.renderHeightMapType, 0u);
        EXPECT_FALSE(entry.renderHeightMapData.has_value());
        EXPECT_FALSE(entry.blobId.has_value());
    }
}

TEST(SubChunkCodecTest, ParsesSubChunkPacketEntriesAndRejectsTruncated) {
    auto const                     subPkt = buildSyntheticSubChunkPacket();
    std::vector<SubChunkEntryData> indexed;
    ASSERT_TRUE(parseSubChunkPacketEntries(subPkt, indexed));
    ASSERT_EQ(indexed.size(), 2u);
    EXPECT_TRUE((indexed[0].coord == SubChunkCoord{0, -32, 3, -6}));
    EXPECT_EQ(indexed[0].result, 1u);
    EXPECT_EQ(indexed[0].serializedSubChunk, std::string("\x09\x01\x02\x03\x04", 5));
    EXPECT_EQ(indexed[0].heightMapType, 1u);
    ASSERT_TRUE(indexed[0].heightMapData.has_value());
    for (std::size_t row = 0; row < 16; ++row) {
        EXPECT_EQ((*indexed[0].heightMapData)[row * 16], 0x10);
        EXPECT_EQ((*indexed[0].heightMapData)[row * 16 + 1], 0x20);
        EXPECT_EQ((*indexed[0].heightMapData)[row * 16 + 2], 0);
    }
    EXPECT_EQ(indexed[0].blobId, 0x1122334455667788ULL);
    EXPECT_TRUE((indexed[1].coord == SubChunkCoord{0, -33, 8, -11}));
    EXPECT_EQ(indexed[1].result, 1u);
    EXPECT_EQ(indexed[1].serializedSubChunk, std::string("\xaa\xbb\xcc", 3));
    EXPECT_FALSE(indexed[1].heightMapData.has_value());
    EXPECT_FALSE(indexed[1].blobId.has_value());

    std::vector<SubChunkEntryData> badOut;
    std::string_view const         subView(subPkt);
    EXPECT_FALSE(parseSubChunkPacketEntries(subView.substr(0, subView.size() - 1u), badOut));
    EXPECT_TRUE(badOut.empty());
}

TEST(SubChunkCodecTest, AllCopiedRenderHeightMapRoundTripsWithoutRowsAndRejectsTypeFive) {
    for (bool legacy : {false, true}) {
        SubChunkPacket packet;
        packet.legacy = legacy;
        auto& entry = packet.entries.emplace_back();
        entry.result = 1;
        entry.payload = "x";
        entry.renderHeightMap.type = 4;
        auto wire = encodeSubChunkPacket(packet).payload;
        // Cereal follows the render type with absent rows and an absent blob ID.
        ASSERT_TRUE(wire.ends_with(legacy ? std::string_view("\x04", 1) : std::string_view("\x04\0\0", 3)));
        auto const decoded = parseSubChunkPacket(wire);
        ASSERT_TRUE(decoded.has_value());
        ASSERT_EQ(decoded->entries.size(), 1u);
        EXPECT_EQ(decoded->entries.front().renderHeightMap.type, 4u);
        EXPECT_TRUE(decoded->entries.front().renderHeightMap.bytes.empty());
        EXPECT_EQ(encodeSubChunkPacket(*decoded).payload, wire);
        for (auto mode : kSupportedModes) {
            replay::ChunkInjectionQueue queue;
            EXPECT_TRUE(queue.enqueue(0, {{PacketIds::SubChunkPacket, wire, mode}}, false));
        }
        replay::ChunkInjectionQueue queue;
        for (auto mode : {6u, 99u}) {
            EXPECT_FALSE(queue.enqueue(0, {{PacketIds::SubChunkPacket, wire, mode}}, false));
        }

        wire[wire.size() - (legacy ? 1 : 3)] = 5;
        EXPECT_FALSE(parseSubChunkPacket(wire).has_value());
        EXPECT_FALSE(queue.enqueue(0, {{PacketIds::SubChunkPacket, wire}}, false));
        entry.renderHeightMap.type = 5;
        EXPECT_TRUE(encodeSubChunkPacket(packet).payload.empty());
    }
}

TEST(SubChunkCodecTest, DecodesCerealSubChunkRequestAndEncodesResponse) {
    std::vector<SubChunkEntryData> indexed;
    ASSERT_TRUE(parseSubChunkPacketEntries(buildSyntheticSubChunkPacket(), indexed));
    ASSERT_EQ(indexed.size(), 2u);

    std::unordered_map<SubChunkCoord, SubChunkEntryData, SubChunkCoordHash> index;
    for (auto const& item : indexed) {
        index.emplace(item.coord, item);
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

    std::vector<SubChunkEntryData> reparsed;
    ASSERT_TRUE(parseSubChunkPacketEntries(response, reparsed));
    ASSERT_EQ(reparsed.size(), 2u);
    EXPECT_TRUE((reparsed[0].coord == SubChunkCoord{0, -32, 3, -6}));
    EXPECT_EQ(reparsed[0].result, indexed[0].result);
    EXPECT_EQ(reparsed[0].serializedSubChunk, indexed[0].serializedSubChunk);
    EXPECT_EQ(reparsed[0].heightMapType, indexed[0].heightMapType);
    EXPECT_TRUE(reparsed[0].heightMapData == indexed[0].heightMapData);
    EXPECT_EQ(reparsed[0].blobId, indexed[0].blobId);
    EXPECT_TRUE((reparsed[1].coord == SubChunkCoord{0, -27, 6, -6}));
    EXPECT_EQ(reparsed[1].result, 6u);
    EXPECT_FALSE(reparsed[1].serializedSubChunk.has_value());
    EXPECT_FALSE(reparsed[1].heightMapData.has_value());
    EXPECT_FALSE(reparsed[1].renderHeightMapData.has_value());
    EXPECT_FALSE(reparsed[1].blobId.has_value());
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
    auto const  bytes = std::string_view(encoded);
    EXPECT_FALSE(decodeSubChunkRequestPacket(bytes.substr(0, bytes.size() - 1u)).has_value());
    EXPECT_FALSE(decodeSubChunkRequestPacket(bytes.substr(0, 19u)).has_value());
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

[[nodiscard]] std::string encodeCerealV5SubChunkRequest(
    int32_t                                   dimension,
    std::vector<SubChunkRequestOffset> const& offsets,
    int32_t                                   centerX,
    int32_t                                   centerY,
    int32_t                                   centerZ
) {
    ByteBuffer buf;
    buf.writeVarInt(dimension);
    buf.writeUnsignedVarInt(static_cast<uint32_t>(offsets.size()));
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

TEST(SubChunkCodecTest, DecodesCerealV5SubChunkRequestWireSamples) {
    auto makeOffsets = [](std::size_t n) {
        std::vector<SubChunkRequestOffset> out;
        out.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            out.push_back(
                SubChunkRequestOffset{
                    .dx = static_cast<int8_t>((i % 5) - 2),
                    .dy = static_cast<int8_t>((i % 3) - 1),
                    .dz = static_cast<int8_t>((i % 7) - 3),
                }
            );
        }
        return out;
    };

    struct SampleCase {
        int32_t     dim;
        std::size_t count;
        std::size_t expectedBytes;
    };
    constexpr SampleCase kCases[] = {
        {0,  9u,   41u },
        {0,  29u,  101u},
        {0,  45u,  149u},
        {2,  0u,   14u },
        {-1, 130u, 405u},
        {1,  1u,   17u },
    };

    for (auto const& tc : kCases) {
        auto const        offsets = makeOffsets(tc.count);
        std::string const encoded = encodeCerealV5SubChunkRequest(tc.dim, offsets, -33, 4, -8);
        EXPECT_EQ(encoded.size(), tc.expectedBytes);

        auto const decoded = decodeSubChunkRequestPacket(encoded);
        ASSERT_TRUE(decoded.has_value());
        EXPECT_EQ(decoded->dimension, tc.dim);
        EXPECT_EQ(decoded->centerX, -33);
        EXPECT_EQ(decoded->centerY, 4);
        EXPECT_EQ(decoded->centerZ, -8);
        ASSERT_EQ(decoded->offsets.size(), tc.count);
        for (std::size_t i = 0; i < tc.count; ++i) {
            EXPECT_EQ(decoded->offsets[i].dx, offsets[i].dx);
            EXPECT_EQ(decoded->offsets[i].dy, offsets[i].dy);
            EXPECT_EQ(decoded->offsets[i].dz, offsets[i].dz);
        }
    }
}

TEST(SubChunkCodecTest, PrefersCerealV5OverFixedWidthOn20ByteAmbiguousPayload) {
    // Cereal v5 (dim=0 -> 0x00, count=2 -> 0x02, 2x (0,0,0), center) is 20 bytes,
    // which in fixed-width LE would look like dim=512, count=0.
    std::vector<SubChunkRequestOffset> const twoZeroOffsets{
        SubChunkRequestOffset{.dx = 0, .dy = 0, .dz = 0},
        SubChunkRequestOffset{.dx = 0, .dy = 0, .dz = 0},
    };
    std::string const encoded = encodeCerealV5SubChunkRequest(0, twoZeroOffsets, 10, 20, -30);
    ASSERT_EQ(encoded.size(), 20u);

    auto const decoded = decodeSubChunkRequestPacket(encoded);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->dimension, 0);
    EXPECT_EQ(decoded->offsets.size(), 2u);
    EXPECT_EQ(decoded->centerX, 10);
    EXPECT_EQ(decoded->centerY, 20);
    EXPECT_EQ(decoded->centerZ, -30);
}

TEST(SubChunkCodecTest, RejectsInvalidCerealV5SubChunkRequest) {
    std::vector<SubChunkRequestOffset> const one{
        SubChunkRequestOffset{.dx = 1, .dy = -1, .dz = 2}
    };
    std::string const encoded = encodeCerealV5SubChunkRequest(-1, one, -33, 4, -8);
    auto const        bytes   = std::string_view(encoded);
    EXPECT_FALSE(decodeSubChunkRequestPacket(bytes.substr(0, bytes.size() - 1u)).has_value());

    std::string withTrailing = encoded;
    withTrailing.push_back('\x00');
    EXPECT_FALSE(decodeSubChunkRequestPacket(withTrailing).has_value());

    constexpr uint32_t kOverCap = 4097u;
    ByteBuffer         overBuf;
    overBuf.writeVarInt(0);
    overBuf.writeUnsignedVarInt(kOverCap);
    overBuf.write(
        std::string(static_cast<std::size_t>(kOverCap) * 3u + 12u, '\0').data(),
        static_cast<std::size_t>(kOverCap) * 3u + 12u
    );
    EXPECT_FALSE(decodeSubChunkRequestPacket(overBuf.view()).has_value());
}

TEST(ReplayDimensionStateTest, ValidatesRecordedHeightRanges) {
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

TEST(PacketCodecTest, ParsesSetDisplayObjectiveHeader) {
    auto const  fullPayload = encodeSetDisplayObjectivePayload("sidebar", "kills", "Top Kills", "dummy", 1);
    auto const  parsed      = parseSetDisplayObjectiveHeader(fullPayload);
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

TEST(PacketCodecTest, RoundTripsAndValidatesRemoveObjective) {
    auto const  encoded = encodeRemoveObjective("sidebar_stats");
    auto const  parsed  = parseRemoveObjectiveName(encoded);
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

TEST(ReplayScoreboardTrackerTest, TracksScoreboardObjectivesAndBuildsRemovalPayloads) {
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

TEST(PacketCodecTest, ParsesContainerOpenAndCloseHeaders) {
    // Valid ContainerOpen with negative block coordinates and negative entity unique ID
    ByteBuffer openBuf;
    openBuf.writeByte(static_cast<uint8_t>(int8_t{2}));
    openBuf.writeByte(static_cast<uint8_t>(int8_t{0}));
    openBuf.writeVarInt(-128);
    openBuf.writeVarInt(-64);
    openBuf.writeVarInt(-512);
    openBuf.writeVarInt64(-9876543210LL);

    auto const parsedOpen = parseContainerOpenHeader(openBuf.view());
    ASSERT_TRUE(parsedOpen.has_value());
    EXPECT_EQ(parsedOpen->containerId, 2);
    EXPECT_EQ(parsedOpen->containerType, 0);
    EXPECT_EQ(parsedOpen->blockX, -128);
    EXPECT_EQ(parsedOpen->blockY, -64);
    EXPECT_EQ(parsedOpen->blockZ, -512);
    EXPECT_EQ(parsedOpen->entityUniqueId, -9876543210LL);

    // Trailing-byte rejection on ContainerOpen
    std::string openWithTrailing(openBuf.view());
    openWithTrailing.push_back('\x00');
    EXPECT_FALSE(parseContainerOpenHeader(openWithTrailing).has_value());

    // Truncated ContainerOpen payloads rejected
    EXPECT_FALSE(parseContainerOpenHeader({}).has_value());
    EXPECT_FALSE(parseContainerOpenHeader(openBuf.view().substr(0, 1u)).has_value());
    EXPECT_FALSE(parseContainerOpenHeader(openBuf.view().substr(0, 2u)).has_value());
    EXPECT_FALSE(parseContainerOpenHeader(openBuf.view().substr(0, openBuf.view().size() - 1u)).has_value());

    // ContainerClose encode / parse round-trip
    auto const closeServer       = encodeContainerClose(5, 0, true);
    auto const parsedCloseServer = parseContainerCloseHeader(closeServer);
    ASSERT_TRUE(parsedCloseServer.has_value());
    EXPECT_EQ(parsedCloseServer->containerId, 5);
    EXPECT_EQ(parsedCloseServer->containerType, 0);
    EXPECT_TRUE(parsedCloseServer->serverInitiatedClose);

    auto const closeClient       = encodeContainerClose(-1, -9, false);
    auto const parsedCloseClient = parseContainerCloseHeader(closeClient);
    ASSERT_TRUE(parsedCloseClient.has_value());
    EXPECT_EQ(parsedCloseClient->containerId, -1);
    EXPECT_EQ(parsedCloseClient->containerType, -9);
    EXPECT_FALSE(parsedCloseClient->serverInitiatedClose);

    // Invalid bool byte (> 1) rejected
    std::string const invalidBool2{static_cast<char>(5), static_cast<char>(0), static_cast<char>(2)};
    std::string const invalidBoolFF{static_cast<char>(5), static_cast<char>(0), static_cast<char>(0xff)};
    EXPECT_FALSE(parseContainerCloseHeader(invalidBool2).has_value());
    EXPECT_FALSE(parseContainerCloseHeader(invalidBoolFF).has_value());

    // Trailing-byte and truncated ContainerClose payloads rejected
    std::string closeWithTrailing = closeServer;
    closeWithTrailing.push_back('\x00');
    EXPECT_FALSE(parseContainerCloseHeader(closeWithTrailing).has_value());
    EXPECT_FALSE(parseContainerCloseHeader({}).has_value());
    EXPECT_FALSE(parseContainerCloseHeader(std::string_view(closeServer).substr(0, 2u)).has_value());
}

TEST(PacketCodecTest, ParsesUpdateTradeAndUpdateEquipHeaders) {
    // UpdateTrade header prefix with negative ZigZag32/64 values and trailing NBT bytes preserved
    ByteBuffer tradeBuf;
    tradeBuf.writeByte(static_cast<uint8_t>(int8_t{3}));
    tradeBuf.writeByte(static_cast<uint8_t>(int8_t{15}));
    tradeBuf.writeVarInt(-1);
    tradeBuf.writeVarInt(-3);
    tradeBuf.writeVarInt64(-4200000001LL);
    tradeBuf.writeVarInt64(-1000000007LL);
    std::size_t const tradeHeaderSize = static_cast<std::size_t>(tradeBuf.getWritePointer());
    tradeBuf.writeString("Trader");
    tradeBuf.writeBool(true);
    tradeBuf.writeBool(false);
    tradeBuf.write("\x0a\x00\x00", 3u);

    auto const parsedTrade = parseUpdateTradeHeader(tradeBuf.view());
    ASSERT_TRUE(parsedTrade.has_value());
    EXPECT_EQ(parsedTrade->containerId, 3);
    EXPECT_EQ(parsedTrade->containerType, 15);
    EXPECT_EQ(parsedTrade->size, -1);
    EXPECT_EQ(parsedTrade->traderTier, -3);
    EXPECT_EQ(parsedTrade->entityUniqueId, -4200000001LL);
    EXPECT_EQ(parsedTrade->lastTradingPlayer, -1000000007LL);

    // Truncated UpdateTrade headers rejected
    EXPECT_FALSE(parseUpdateTradeHeader({}).has_value());
    EXPECT_FALSE(parseUpdateTradeHeader(tradeBuf.view().substr(0, 1u)).has_value());
    EXPECT_FALSE(parseUpdateTradeHeader(tradeBuf.view().substr(0, 2u)).has_value());
    EXPECT_FALSE(parseUpdateTradeHeader(tradeBuf.view().substr(0, tradeHeaderSize - 1u)).has_value());

    // UpdateEquip header prefix with negative ZigZag32/64 values and trailing NBT bytes preserved
    ByteBuffer equipBuf;
    equipBuf.writeByte(static_cast<uint8_t>(int8_t{4}));
    equipBuf.writeByte(static_cast<uint8_t>(int8_t{12}));
    equipBuf.writeVarInt(-2);
    equipBuf.writeVarInt64(-7777777777LL);
    std::size_t const equipHeaderSize = static_cast<std::size_t>(equipBuf.getWritePointer());
    equipBuf.write("\x0a\x01\x02\x03\x00", 5u);

    auto const parsedEquip = parseUpdateEquipHeader(equipBuf.view());
    ASSERT_TRUE(parsedEquip.has_value());
    EXPECT_EQ(parsedEquip->containerId, 4);
    EXPECT_EQ(parsedEquip->containerType, 12);
    EXPECT_EQ(parsedEquip->size, -2);
    EXPECT_EQ(parsedEquip->entityUniqueId, -7777777777LL);

    // Truncated UpdateEquip headers rejected
    EXPECT_FALSE(parseUpdateEquipHeader({}).has_value());
    EXPECT_FALSE(parseUpdateEquipHeader(equipBuf.view().substr(0, 1u)).has_value());
    EXPECT_FALSE(parseUpdateEquipHeader(equipBuf.view().substr(0, 2u)).has_value());
    EXPECT_FALSE(parseUpdateEquipHeader(equipBuf.view().substr(0, equipHeaderSize - 1u)).has_value());
}

TEST(PacketLifecycleTest, IdentifiesEntityMovementPacketsAndReadsRuntimeId) {
    EXPECT_TRUE(playback::packet::isEntityMovementPacket(PacketIds::MoveAbsoluteActor));
    EXPECT_TRUE(playback::packet::isEntityMovementPacket(PacketIds::MovePlayer));
    EXPECT_TRUE(playback::packet::isEntityMovementPacket(PacketIds::MoveDeltaActor));

    EXPECT_FALSE(playback::packet::isEntityMovementPacket(PacketIds::StartGame));
    EXPECT_FALSE(playback::packet::isEntityMovementPacket(PacketIds::SetTime));
    EXPECT_FALSE(playback::packet::isEntityMovementPacket(PacketIds::CorrectPlayerMovePredictionPacket));
    EXPECT_FALSE(playback::packet::isEntityMovementPacket(0u));
    EXPECT_FALSE(playback::packet::isEntityMovementPacket(65535u));

    // Single-byte varint64 with trailing payload bytes
    std::string const singleBytePayload = std::string("\x07\xaa\xbb", 3);
    EXPECT_EQ(
        playback::packet::readMovementPacketRuntimeId(PacketIds::MovePlayer, singleBytePayload),
        std::optional<uint64_t>{7ULL}
    );
    EXPECT_EQ(
        playback::packet::readMovementPacketRuntimeId(PacketIds::MoveAbsoluteActor, std::string("\x00", 1)),
        std::optional<uint64_t>{0ULL}
    );
    EXPECT_EQ(
        playback::packet::readMovementPacketRuntimeId(PacketIds::MoveDeltaActor, std::string("\x7f", 1)),
        std::optional<uint64_t>{127ULL}
    );

    // Multi-byte varint64
    ByteBuffer multiBuf;
    multiBuf.writeUnsignedVarInt64(0x123456789abcdef0ULL);
    multiBuf.writeByte(0x55u);
    EXPECT_EQ(
        playback::packet::readMovementPacketRuntimeId(PacketIds::MoveAbsoluteActor, multiBuf.view()),
        std::optional<uint64_t>{0x123456789abcdef0ULL}
    );

    ByteBuffer maxBuf;
    maxBuf.writeUnsignedVarInt64(std::numeric_limits<uint64_t>::max());
    EXPECT_EQ(
        playback::packet::readMovementPacketRuntimeId(PacketIds::MoveDeltaActor, maxBuf.view()),
        std::optional<uint64_t>{std::numeric_limits<uint64_t>::max()}
    );

    // Reject non-movement packets, empty payload, truncated varint, and overlong varint
    EXPECT_FALSE(playback::packet::readMovementPacketRuntimeId(PacketIds::SetTime, singleBytePayload).has_value());
    EXPECT_FALSE(playback::packet::readMovementPacketRuntimeId(PacketIds::MovePlayer, "").has_value());
    EXPECT_FALSE(
        playback::packet::readMovementPacketRuntimeId(PacketIds::MovePlayer, std::string("\x80", 1)).has_value()
    );
    EXPECT_FALSE(
        playback::packet::readMovementPacketRuntimeId(PacketIds::MoveAbsoluteActor, std::string("\x80\x80", 2))
            .has_value()
    );
    std::string overlongVarint(10, '\x80');
    overlongVarint.push_back('\x01');
    EXPECT_FALSE(playback::packet::readMovementPacketRuntimeId(PacketIds::MoveDeltaActor, overlongVarint).has_value());
}

TEST(ReplayScreenPreviewStateTest, TracksScreenPreviewIntervalsAndPoppableScreens) {
    // Poppable screen classification
    EXPECT_TRUE(playback::core::replay::isReplayPoppableScreen("inventory_screen"));
    EXPECT_TRUE(playback::core::replay::isReplayPoppableScreen("small_chest_screen"));
    EXPECT_TRUE(playback::core::replay::isReplayPoppableScreen("trade_screen"));
    EXPECT_TRUE(playback::core::replay::isReplayPoppableScreen("trade2.trade_screen"));
    EXPECT_TRUE(playback::core::replay::isReplayPoppableScreen("horse_screen"));
    EXPECT_TRUE(playback::core::replay::isReplayPoppableScreen("third_party_server_screen"));
    EXPECT_FALSE(playback::core::replay::isReplayPoppableScreen("hud_screen"));
    EXPECT_FALSE(playback::core::replay::isReplayPoppableScreen("pause_screen"));
    EXPECT_FALSE(playback::core::replay::isReplayPoppableScreen(""));

    playback::core::replay::ReplayScreenPreviewState state;

    // Open and close container interval
    auto const openContainer = state.recordOpen(PacketIds::ContainerOpen, 1, 10, "chest", /*seeking=*/false);
    ASSERT_NE(openContainer.screen, nullptr);
    EXPECT_FALSE(openContainer.updatedTradeInPlace);
    EXPECT_FALSE(openContainer.shouldDispatchTradeRefresh);
    EXPECT_FALSE(openContainer.shouldReplaceActive);
    EXPECT_TRUE(openContainer.shouldOpenNow);
    EXPECT_EQ(state.recordedScreens().size(), 1u);

    state.setActive(
        playback::core::replay::ActiveScreenPreview{
            .packetId  = PacketIds::ContainerOpen,
            .id        = 1,
            .type      = 0,
            .openTick  = 10,
            .entityRaw = 42,
        }
    );
    EXPECT_TRUE(state.shouldCloseForRemovedActor(42));
    EXPECT_FALSE(state.shouldCloseForRemovedActor(99));
    EXPECT_FALSE(state.shouldCloseForRemovedActor(-1));

    // Mismatched ContainerClose ID does not close the interval or active screen
    EXPECT_FALSE(state.recordClose(PacketIds::ContainerClose, 99, 15, /*seeking=*/false));
    EXPECT_EQ(state.recordedScreens()[0].closeTick, -1);

    // Matching ContainerClose ID closes the interval and requests closing active preview
    EXPECT_TRUE(state.recordClose(PacketIds::ContainerClose, 1, 20, /*seeking=*/false));
    EXPECT_EQ(state.recordedScreens()[0].closeTick, 20);
    state.clearActive();
    EXPECT_FALSE(state.shouldCloseForRemovedActor(42));

    // UpdateTrade open and in-place refresh paths
    auto const openTrade = state.recordOpen(PacketIds::UpdateTrade, 3, 30, "trade_v1", /*seeking=*/false);
    ASSERT_NE(openTrade.screen, nullptr);
    EXPECT_FALSE(openTrade.updatedTradeInPlace);
    EXPECT_TRUE(openTrade.shouldOpenNow);
    EXPECT_EQ(state.recordedScreens().size(), 2u);

    state.setActive(
        playback::core::replay::ActiveScreenPreview{
            .packetId  = PacketIds::UpdateTrade,
            .id        = 3,
            .type      = 15,
            .openTick  = 30,
            .entityRaw = 77,
        }
    );

    // In-place refresh while matching trade screen is active dispatches refresh
    auto const tradeRefreshActive = state.recordOpen(PacketIds::UpdateTrade, 3, 35, "trade_v2", /*seeking=*/false);
    ASSERT_NE(tradeRefreshActive.screen, nullptr);
    EXPECT_TRUE(tradeRefreshActive.updatedTradeInPlace);
    EXPECT_TRUE(tradeRefreshActive.shouldDispatchTradeRefresh);
    EXPECT_FALSE(tradeRefreshActive.shouldReplaceActive);
    EXPECT_FALSE(tradeRefreshActive.shouldOpenNow);
    EXPECT_EQ(tradeRefreshActive.screen->payload, "trade_v2");
    EXPECT_EQ(state.recordedScreens().size(), 2u);

    // In-place refresh while a different screen is active replaces active and opens now
    state.setActive(
        playback::core::replay::ActiveScreenPreview{
            .packetId  = PacketIds::ContainerOpen,
            .id        = 9,
            .type      = 0,
            .openTick  = 32,
            .entityRaw = -1,
        }
    );
    EXPECT_FALSE(state.shouldCloseForRemovedActor(-1));
    auto const tradeRefreshReplace = state.recordOpen(PacketIds::UpdateTrade, 3, 38, "trade_v3", /*seeking=*/false);
    ASSERT_NE(tradeRefreshReplace.screen, nullptr);
    EXPECT_TRUE(tradeRefreshReplace.updatedTradeInPlace);
    EXPECT_FALSE(tradeRefreshReplace.shouldDispatchTradeRefresh);
    EXPECT_TRUE(tradeRefreshReplace.shouldReplaceActive);
    EXPECT_TRUE(tradeRefreshReplace.shouldOpenNow);
    EXPECT_EQ(tradeRefreshReplace.screen->payload, "trade_v3");
    EXPECT_EQ(state.recordedScreens().size(), 2u);

    // In-place refresh during seek updates payload without dispatching or opening
    auto const tradeRefreshSeek = state.recordOpen(PacketIds::UpdateTrade, 3, 40, "trade_v4", /*seeking=*/true);
    ASSERT_NE(tradeRefreshSeek.screen, nullptr);
    EXPECT_TRUE(tradeRefreshSeek.updatedTradeInPlace);
    EXPECT_FALSE(tradeRefreshSeek.shouldDispatchTradeRefresh);
    EXPECT_FALSE(tradeRefreshSeek.shouldReplaceActive);
    EXPECT_FALSE(tradeRefreshSeek.shouldOpenNow);
    EXPECT_EQ(tradeRefreshSeek.screen->payload, "trade_v4");

    // Duplicate open at the same tick is deduplicated and implicitly closes prior open interval
    auto const openForm = state.recordOpen(PacketIds::ShowModalForm, 7, 50, "form_a", /*seeking=*/false);
    ASSERT_NE(openForm.screen, nullptr);
    EXPECT_TRUE(openForm.shouldReplaceActive);
    EXPECT_TRUE(openForm.shouldOpenNow);
    EXPECT_EQ(state.recordedScreens().size(), 3u);
    EXPECT_EQ(state.recordedScreens()[1].closeTick, 50);

    state.setActive(
        playback::core::replay::ActiveScreenPreview{
            .packetId  = PacketIds::ShowModalForm,
            .id        = 7,
            .type      = 0,
            .openTick  = 50,
            .entityRaw = -1,
        }
    );
    auto const dupForm = state.recordOpen(PacketIds::ShowModalForm, 7, 50, "form_a", /*seeking=*/false);
    ASSERT_NE(dupForm.screen, nullptr);
    EXPECT_EQ(state.recordedScreens().size(), 3u);
    EXPECT_FALSE(dupForm.shouldReplaceActive);
    EXPECT_TRUE(dupForm.shouldOpenNow);

    // recordedScreenOpenAt landing lookup and activeMatchesLanding
    EXPECT_EQ(state.recordedScreenOpenAt(10), nullptr);
    auto const* at15 = state.recordedScreenOpenAt(15);
    ASSERT_NE(at15, nullptr);
    EXPECT_EQ(at15->packetId, PacketIds::ContainerOpen);
    EXPECT_EQ(at15->id, 1);
    auto const* at20 = state.recordedScreenOpenAt(20);
    ASSERT_NE(at20, nullptr);
    EXPECT_EQ(at20->packetId, PacketIds::ContainerOpen);
    EXPECT_EQ(state.recordedScreenOpenAt(21), nullptr);

    auto const* at40 = state.recordedScreenOpenAt(40);
    ASSERT_NE(at40, nullptr);
    EXPECT_EQ(at40->packetId, PacketIds::UpdateTrade);
    EXPECT_EQ(at40->id, 3);
    EXPECT_FALSE(state.activeMatchesLanding(40));

    auto const* at55 = state.recordedScreenOpenAt(55);
    ASSERT_NE(at55, nullptr);
    EXPECT_EQ(at55->packetId, PacketIds::ShowModalForm);
    EXPECT_EQ(at55->id, 7);
    EXPECT_TRUE(state.activeMatchesLanding(55));

    // tryBeginCloseWaitTick cap at kMaxCloseWaitTicks (20)
    EXPECT_EQ(playback::core::replay::ReplayScreenPreviewState::kMaxCloseWaitTicks, 20);
    for (int i = 0; i < playback::core::replay::ReplayScreenPreviewState::kMaxCloseWaitTicks; ++i) {
        EXPECT_TRUE(state.tryBeginCloseWaitTick());
    }
    EXPECT_EQ(state.closeWaitTicks(), 20);
    EXPECT_FALSE(state.tryBeginCloseWaitTick());
    EXPECT_EQ(state.closeWaitTicks(), 20);
    state.resetCloseWaitTicks();
    EXPECT_EQ(state.closeWaitTicks(), 0);
    EXPECT_TRUE(state.tryBeginCloseWaitTick());

    // Skip-log dedupe (shouldLogSkip / noteSkipped)
    EXPECT_TRUE(state.shouldLogSkip(50, "blocked"));
    state.noteSkipped(50, "blocked", /*markTried=*/false);
    EXPECT_FALSE(state.shouldLogSkip(50, "blocked"));
    EXPECT_TRUE(state.shouldLogSkip(50, "other"));
    EXPECT_TRUE(state.shouldLogSkip(51, "blocked"));
    state.noteSkipped(51, "blocked", /*markTried=*/true);
    EXPECT_EQ(state.triedOpenTick(), 51);
    EXPECT_FALSE(state.shouldLogSkip(51, "blocked"));

    // reset() clears all state
    state.reset();
    EXPECT_TRUE(state.recordedScreens().empty());
    EXPECT_FALSE(state.active().has_value());
    EXPECT_EQ(state.triedOpenTick(), -1);
    EXPECT_EQ(state.closeWaitTicks(), 0);
    EXPECT_EQ(state.previewTicks(), 0);
    EXPECT_TRUE(state.shouldLogSkip(51, "blocked"));
}

using replay::PreviewTransition;
using replay::ReplayScreenPreviewState;

game::SessionState previewTop(std::string name, bool open, int pops = 0) {
    game::SessionState top;
    top.inWorld           = true;
    top.screenName        = std::move(name);
    top.screenOpen        = open;
    top.scheduledPopCount = pops;
    return top;
}

struct ChestPreviewTest : ::testing::Test {
    ReplayScreenPreviewState state;
    ReplayScreenPreviewState::Clock::time_point const start{};
    game::SessionState const hud   = previewTop("hud_screen", false);
    game::SessionState const chest = previewTop("small_chest_screen", true);

    void SetUp() override { state.setActive({PacketIds::ContainerOpen, 2, 0, 10}, start); }
};

TEST_F(ChestPreviewTest, DelayedNativePushSurvivesFastReplayTicks) {
    using std::chrono::milliseconds;
    for (int delay : {430, 477}) {
        state.setActive({PacketIds::ContainerOpen, 2, 0, 10}, start);
        for (int tick = 1; tick <= 8; ++tick) {
            EXPECT_EQ(state.advanceActive(hud, false, start + milliseconds(50 * tick)), PreviewTransition::Unchanged);
        }
        ASSERT_TRUE(state.active());
        EXPECT_FALSE(state.active()->nativeOpenObserved);
        EXPECT_EQ(state.advanceActive(chest, false, start + milliseconds(delay)), PreviewTransition::Observed);
        EXPECT_TRUE(state.active()->nativeOpenObserved);
    }
}

TEST_F(ChestPreviewTest, NativeOpenGraceDeadlineStartsLatePushWatch) {
    auto const deadline = start + ReplayScreenPreviewState::kNativeOpenGraceDuration;
    EXPECT_EQ(state.advanceActive(hud, false, deadline - std::chrono::milliseconds(1)), PreviewTransition::Unchanged);
    EXPECT_EQ(state.advanceActive(hud, false, deadline), PreviewTransition::TimedOut);
    EXPECT_FALSE(state.active());
    ASSERT_TRUE(state.closing());
    EXPECT_TRUE(state.closing()->latePushWatch);
    EXPECT_TRUE(state.takeClosePacket());
    EXPECT_FALSE(state.takeCloseAck(hud));
    EXPECT_FALSE(state.shouldPopClosingScreen(hud));
    EXPECT_FALSE(state.endCloseTick());
    EXPECT_FALSE(state.shouldPopClosingScreen(previewTop("trade_screen", true)));
    EXPECT_TRUE(state.shouldPopClosingScreen(chest));
    ASSERT_TRUE(state.closing());
    EXPECT_FALSE(state.closing()->latePushWatch);
    EXPECT_FALSE(state.takeClosePacket());
    EXPECT_FALSE(state.takeCloseAck(chest));
    EXPECT_TRUE(state.takeCloseAck(hud));
    EXPECT_FALSE(state.takeCloseAck(hud));
    EXPECT_FALSE(state.shouldPopClosingScreen(hud));
    EXPECT_FALSE(state.closing());
    EXPECT_EQ(state.closeWaitTicks(), 0);
}

TEST_F(ChestPreviewTest, CloseAckRequiresClosePacketAndConfirmedIdleHud) {
    ASSERT_EQ(state.advanceActive(chest, false, start), PreviewTransition::Observed);
    state.beginClose();
    EXPECT_FALSE(state.takeCloseAck(hud));
    ASSERT_TRUE(state.takeClosePacket());
    auto outside = hud;
    outside.inWorld = false;
    for (auto const& top : {chest, outside, previewTop("", false), previewTop("hud_screen", true),
                            previewTop("hud_screen", false, -1), previewTop("hud_screen", false, 1)}) {
        EXPECT_FALSE(state.takeCloseAck(top));
    }
    EXPECT_FALSE(state.shouldPopClosingScreen(hud));
    ASSERT_TRUE(state.closing());
    EXPECT_FALSE(state.closing()->closeAckSent);
    EXPECT_TRUE(state.takeCloseAck(hud));
    EXPECT_TRUE(state.closing()->closeAckSent);
    EXPECT_FALSE(state.takeCloseAck(hud));
    EXPECT_FALSE(state.shouldPopClosingScreen(hud));
    EXPECT_FALSE(state.closing());
    EXPECT_FALSE(state.takeCloseAck(hud));
}

TEST_F(ChestPreviewTest, ModalCloseFinishesWithoutContainerAck) {
    state.setActive({PacketIds::ShowModalForm, 7, -1, 11}, start);
    auto const form = previewTop("third_party_server_screen", true);
    ASSERT_EQ(state.advanceActive(form, false, start), PreviewTransition::Observed);
    state.beginClose();
    ASSERT_TRUE(state.takeClosePacket());
    EXPECT_FALSE(state.takeCloseAck(hud));
    EXPECT_FALSE(state.shouldPopClosingScreen(hud));
    EXPECT_FALSE(state.closing());
}

TEST_F(ChestPreviewTest, OnlyUnnamedOpenScreenWithoutPendingPopCanSubstituteForChest) {
    for (auto const& top : {previewTop("inventory_screen", true), previewTop("pause_screen", true),
                            previewTop("hud_screen", true), previewTop("", false), previewTop("", true, 1)}) {
        EXPECT_EQ(state.advanceActive(top, false, start), PreviewTransition::Unchanged);
        ASSERT_TRUE(state.active());
        EXPECT_FALSE(state.active()->nativeOpenObserved);
    }
    EXPECT_EQ(state.advanceActive(previewTop("", true), false, start), PreviewTransition::Observed);
    state.setActive({PacketIds::ContainerOpen, 2, 0, 10}, start);
    EXPECT_EQ(state.advanceActive(previewTop("", true, -1), false, start), PreviewTransition::Observed);
}

TEST_F(ChestPreviewTest, ObservedRequiresConfirmedIdleHudOutsideSeekToDismiss) {
    auto const later = start + std::chrono::seconds(4);
    ASSERT_EQ(state.advanceActive(chest, false, start), PreviewTransition::Observed);
    auto outside = hud;
    outside.inWorld = false;
    for (auto const& top : {outside, previewTop("", false), previewTop("hud_screen", true),
                            previewTop("hud_screen", false, -1), previewTop("hud_screen", false, 1)}) {
        EXPECT_EQ(state.advanceActive(top, false, later), PreviewTransition::Unchanged);
        ASSERT_TRUE(state.active());
        EXPECT_TRUE(state.active()->nativeOpenObserved);
    }
    EXPECT_EQ(state.advanceActive(hud, true, later), PreviewTransition::Unchanged);
    EXPECT_EQ(state.advanceActive(hud, false, later), PreviewTransition::Dismissed);
    EXPECT_FALSE(state.active());
    EXPECT_FALSE(state.closing());
}

TEST_F(ChestPreviewTest, CloseTimeoutStopsPopsButKeepsAckUntilIdleHud) {
    ASSERT_EQ(state.advanceActive(chest, false, start), PreviewTransition::Observed);
    state.beginClose();
    EXPECT_TRUE(state.takeClosePacket());
    state.setActive({PacketIds::ContainerOpen, 3, 1, 12}, start);
    EXPECT_FALSE(state.active());
    for (int tick = 0; tick < 20; ++tick) {
        state.beginClose();
        ASSERT_TRUE(state.closing());
        EXPECT_EQ(state.closing()->id, 2);
        EXPECT_FALSE(state.takeClosePacket());
        EXPECT_FALSE(state.shouldPopClosingScreen(previewTop("inventory_screen", true)));
        EXPECT_FALSE(state.shouldPopClosingScreen(previewTop("trade_screen", true)));
        EXPECT_FALSE(state.shouldPopClosingScreen(previewTop("", true)));
        EXPECT_FALSE(state.shouldPopClosingScreen(previewTop("hud_screen", false, -1)));
        EXPECT_FALSE(state.shouldPopClosingScreen(previewTop("small_chest_screen", true, 1)));
        EXPECT_EQ(state.shouldPopClosingScreen(chest), tick < 3);
        EXPECT_FALSE(state.shouldPopClosingScreen(chest));
        EXPECT_EQ(state.endCloseTick(), tick == 19);
    }
    ASSERT_TRUE(state.closing());
    EXPECT_FALSE(state.waitingForClose());
    EXPECT_FALSE(state.takeCloseAck(chest));
    EXPECT_FALSE(state.shouldPopClosingScreen(chest));
    EXPECT_TRUE(state.takeCloseAck(hud));
    EXPECT_FALSE(state.shouldPopClosingScreen(hud));
    EXPECT_FALSE(state.closing());
    EXPECT_EQ(state.closeWaitTicks(), 0);
}

TEST(ReplayScreenPreviewStateTest, DynamicContentsUseExclusiveCursorAndDeduplicateBackwardReads) {
    ReplayScreenPreviewState state;
    for (int id : {0, 119, 120}) {
        ASSERT_TRUE(state.recordOpen(PacketIds::ContainerOpen, id, 10, "open", true).screen);
        std::string const payload(2, static_cast<char>(id));
        state.recordContainerContents(49, payload, 10);
        state.recordContainerContents(50, payload, 15);
        EXPECT_TRUE(state.containerContentsForInterval(10, 16).empty());
        state.reset();
    }
    for (int pass = 0; pass < 2; ++pass) {
        ASSERT_TRUE(state.recordOpen(PacketIds::ContainerOpen, 2, 10, "open", true).screen);
        state.recordContainerContents(49, "\002base", 10);
        state.recordContainerContents(50, "\003other", 11);
        state.recordContainerContents(50, "\002slot", 15);
        state.recordContainerContents(49, "\002replacement", 18);
    }
    EXPECT_TRUE(state.containerContentsForInterval(10, 10).empty());
    auto const before = state.containerContentsForInterval(10, 15);
    ASSERT_EQ(before.size(), 1u);
    EXPECT_EQ(before.front().payload, "\002base");
    auto const after = state.containerContentsForInterval(10, 16);
    ASSERT_EQ(after.size(), 2u);
    EXPECT_EQ(after.back().payload, "\002slot");
    auto const latest = state.containerContentsForInterval(10, 19);
    ASSERT_EQ(latest.size(), 1u);
    EXPECT_EQ(latest.front().payload, "\002replacement");
}

TEST(ReplayScreenPreviewStateTest, CacheBoundsPacketsBytesAndIntervalsWhilePreservingLatestBaseline) {
    ReplayScreenPreviewState state;
    for (int tick : {0, 200, 400}) {
        ASSERT_TRUE(state.recordOpen(PacketIds::ContainerOpen, 2, tick, "open", true).screen);
        state.recordContainerContents(49, "\002base", tick);
        for (int i = 1; i <= 128; ++i) state.recordContainerContents(50, "\002slot", tick + i);
        auto const contents = state.containerContentsForInterval(tick, tick + 129);
        ASSERT_EQ(contents.size(), 128u);
        EXPECT_EQ(contents.front().packetId, 49);
        EXPECT_EQ(contents[1].tick, tick + 2);
        EXPECT_EQ(contents.back().tick, tick + 128);
    }
    EXPECT_TRUE(state.containerContentsForInterval(0, 129).empty());
    EXPECT_EQ(state.containerContentsForInterval(200, 329).size(), 128u);
    state.reset();
    std::string const large(128 * 1024, '\002');
    for (int tick : {0, 10, 20}) {
        ASSERT_TRUE(state.recordOpen(PacketIds::ContainerOpen, 2, tick, "open", true).screen);
        state.recordContainerContents(49, large, tick);
        state.recordContainerContents(50, large, tick + 1);
        state.recordContainerContents(50, large, tick + 2);
        auto const contents = state.containerContentsForInterval(tick, tick + 3);
        ASSERT_EQ(contents.size(), 2u);
        EXPECT_EQ(contents.back().tick, tick + 2);
    }
    EXPECT_TRUE(state.containerContentsForInterval(0, 3).empty());
    EXPECT_EQ(state.containerContentsForInterval(10, 13).size(), 2u);
    state.reset();
    for (int tick = 0; tick <= 64; ++tick) {
        ASSERT_TRUE(state.recordOpen(PacketIds::ContainerOpen, 2, tick, "open", true).screen);
        state.recordContainerContents(49, "\002base", tick);
    }
    EXPECT_TRUE(state.containerContentsForInterval(0, 1).empty());
    EXPECT_EQ(state.containerContentsForInterval(1, 2).size(), 1u);
    EXPECT_EQ(state.containerContentsForInterval(64, 65).size(), 1u);
}

TEST_F(ChestPreviewTest, ResetDropsClosingAndCachedContentsEvenWhenIntervalIdentityIsReused) {
    ASSERT_TRUE(state.recordOpen(PacketIds::ContainerOpen, 2, 10, "open", true).screen);
    state.recordContainerContents(49, "\002base", 10);
    ASSERT_EQ(state.containerContentsForInterval(10, 11).size(), 1u);
    state.beginClose();
    ASSERT_TRUE(state.closing());
    state.reset();
    EXPECT_FALSE(state.closing());
    EXPECT_FALSE(state.takeClosePacket());
    ASSERT_TRUE(state.recordOpen(PacketIds::ContainerOpen, 2, 10, "open", true).screen);
    state.recordContainerContents(50, "\002slot", 11);
    EXPECT_TRUE(state.containerContentsForInterval(10, 12).empty());
}

TEST(PacketCodecTest, RemapsStartGameAndUpdateTradeAndRejectsUnknownPlayerListAction) {
    game::fake::ScopedFakeContext ctx;
    auto const native = game::fake::nativeRemap(ctx);
    LocalPlayerRemapSpec const spec{
        .sourceUniqueId  = int64_t{1001},
        .sourceRuntimeId = uint64_t{2002},
        .sourceUuid      = kAliceUuid,
        .targetUniqueId  = kRecordedPlayerUniqueId,
        .targetRuntimeId = kRecordedPlayerRuntimeId,
        .targetUuid      = kSyntheticRecordedPlayerUuid,
    };

    // StartGame remap
    ByteBuffer startGame;
    startGame.writeVarInt64(1001);
    startGame.writeUnsignedVarInt64(2002);
    startGame.writeVarInt(0);
    startGame.writeFloat(1.0f);
    startGame.writeFloat(64.0f);
    startGame.writeFloat(-2.0f);
    startGame.writeFloat(0.0f);
    startGame.writeFloat(90.0f);
    auto const remappedStart = remapLocalPlayerPacket(PacketIds::StartGame, startGame.view(), spec, {}, native);
    ASSERT_EQ(remappedStart.status, LocalPlayerRemapStatus::Remapped);
    auto const parsedStart = parseStartGameIdentity(remappedStart.payload);
    ASSERT_TRUE(parsedStart.has_value());
    EXPECT_EQ(parsedStart->entityUniqueId, kRecordedPlayerUniqueId);
    EXPECT_EQ(parsedStart->runtimeId, kRecordedPlayerRuntimeId);

    // UpdateTrade remap
    ByteBuffer tradeBuf;
    tradeBuf.writeByte(3u);
    tradeBuf.writeByte(15u);
    tradeBuf.writeVarInt(-1);
    tradeBuf.writeVarInt(2);
    tradeBuf.writeVarInt64(999);
    tradeBuf.writeVarInt64(1001);
    tradeBuf.writeString("Trader");
    tradeBuf.writeBool(true);
    tradeBuf.writeBool(false);
    tradeBuf.write("\x0a\x00\x00", 3u);
    auto const remappedTrade = remapLocalPlayerPacket(PacketIds::UpdateTrade, tradeBuf.view(), spec);
    ASSERT_EQ(remappedTrade.status, LocalPlayerRemapStatus::Remapped);
    auto const parsedTrade = parseUpdateTradeHeader(remappedTrade.payload);
    ASSERT_TRUE(parsedTrade.has_value());
    EXPECT_EQ(parsedTrade->entityUniqueId, 999);
    EXPECT_EQ(parsedTrade->lastTradingPlayer, kRecordedPlayerUniqueId);

    // NotApplicable / SourceUnresolved / Unsupported
    EXPECT_EQ(
        remapLocalPlayerPacket(PacketIds::SetTime, startGame.view(), spec).status,
        LocalPlayerRemapStatus::NotApplicable
    );
    EXPECT_EQ(
        remapLocalPlayerPacket(PacketIds::StartGame, startGame.view(), LocalPlayerRemapSpec{}).status,
        LocalPlayerRemapStatus::SourceUnresolved
    );
    for (auto mode : kSupportedModes) {
        auto const result = remapLocalPlayerPacket(PacketIds::StartGame, startGame.view(), spec, mode, native);
        EXPECT_EQ(result.status, LocalPlayerRemapStatus::Remapped);
        EXPECT_EQ(result.payload, remappedStart.payload);
    }
    for (auto mode : {6u, 99u}) {
        EXPECT_EQ(
            remapLocalPlayerPacket(PacketIds::StartGame, startGame.view(), spec, mode, native).status,
            LocalPlayerRemapStatus::Unsupported
        );
    }

    // Unknown PlayerList action/variant tag fails and preserves caller output vector (commit-on-success)
    ByteBuffer badPlayerList;
    badPlayerList.writeUnsignedVarInt(1u);
    badPlayerList.writeByte(2u);
    badPlayerList.writeByte(2u);
    badPlayerList.write(kAliceUuid.data(), kAliceUuid.size());

    std::vector<PlayerListEntrySummary> sentinel{
        PlayerListEntrySummary{.uuid = kAliceUuid, .uniqueId = 123, .name = "Sentinel", .isRemove = false}
    };
    EXPECT_FALSE(parsePlayerListEntries(badPlayerList.view(), sentinel));
    ASSERT_EQ(sentinel.size(), 1u);
    EXPECT_EQ(sentinel[0].uniqueId, 123);
    EXPECT_EQ(sentinel[0].name, "Sentinel");
    EXPECT_EQ(
        remapLocalPlayerPacket(PacketIds::PlayerList, badPlayerList.view(), spec, {}, native).status,
        LocalPlayerRemapStatus::Failed
    );
}

TEST(TerrainPacketFilterTest, ClassifiesFullChunkDataAndSubChunkPackets) {
    using core::recording::filterTerrainPacket;
    using core::recording::TerrainFilterStatus;

    // Non-terrain packet
    EXPECT_EQ(filterTerrainPacket(PacketIds::SetTime, "\x00").status, TerrainFilterStatus::NotTerrain);

    // FullChunkData helper
    auto buildLevelChunk = [](int32_t dim, int32_t cx, int32_t cz, bool requestMode, bool cacheEnabled) {
        ByteBuffer buf;
        buf.writeVarInt(cx);
        buf.writeVarInt(cz);
        buf.writeVarInt(dim);
        buf.writeUnsignedVarInt(0u);
        buf.writeBool(requestMode);
        if (requestMode) {
            buf.writeVarInt(-1);
        }
        buf.writeBool(cacheEnabled);
        buf.writeUnsignedVarInt(0u);
        buf.writeString("");
        buf.writeBool(false);
        return std::move(buf.mBuffer);
    };

    // Valid FullChunkData (non-cached)
    auto const validChunk =
        filterTerrainPacket(PacketIds::FullChunkData, buildLevelChunk(0, 4, -7, true, false));
    EXPECT_EQ(validChunk.status, TerrainFilterStatus::Accepted);
    ASSERT_TRUE(validChunk.levelChunk.has_value());
    EXPECT_EQ(validChunk.levelChunk->dimension, 0);
    EXPECT_EQ(validChunk.levelChunk->chunkX, 4);
    EXPECT_EQ(validChunk.levelChunk->chunkZ, -7);
    EXPECT_TRUE(validChunk.levelChunk->requestMode);
    EXPECT_FALSE(validChunk.levelChunk->cacheEnabled);
    EXPECT_EQ(validChunk.dimension, std::optional<int32_t>{0});

    // Blob-cached FullChunkData
    auto const cachedChunk =
        filterTerrainPacket(PacketIds::FullChunkData, buildLevelChunk(0, 4, -7, true, true));
    EXPECT_EQ(cachedChunk.status, TerrainFilterStatus::DegradedBlobDependent);

    // Invalid FullChunkData
    EXPECT_EQ(
        filterTerrainPacket(PacketIds::FullChunkData, std::string_view("\x80", 1)).status,
        TerrainFilterStatus::DegradedInvalid
    );

    // SubChunkPacket helper
    auto buildSubChunk = [](bool                                         cacheEnabled,
                            int32_t                                      dim,
                            int32_t                                      cx,
                            int32_t                                      cy,
                            int32_t                                      cz,
                            std::vector<SubChunkEntryData> const& entries) {
        ByteBuffer buf;
        buf.writeBool(cacheEnabled);
        buf.writeVarInt(dim);
        buf.writeUnsignedInt(static_cast<uint32_t>(cx));
        buf.writeUnsignedInt(static_cast<uint32_t>(cy));
        buf.writeUnsignedInt(static_cast<uint32_t>(cz));
        buf.writeUnsignedVarInt(static_cast<uint32_t>(entries.size()));
        for (auto const& e : entries) {
            buf.writeByte(static_cast<uint8_t>(static_cast<int8_t>(e.coord.x - cx)));
            buf.writeByte(static_cast<uint8_t>(static_cast<int8_t>(e.coord.y - cy)));
            buf.writeByte(static_cast<uint8_t>(static_cast<int8_t>(e.coord.z - cz)));
            buf.writeByte(e.result);
            buf.writeBool(e.serializedSubChunk.has_value());
            if (e.serializedSubChunk) buf.writeString(*e.serializedSubChunk);
            buf.writeByte(0u);
            buf.writeBool(false);
            buf.writeByte(0u);
            buf.writeBool(false);
            buf.writeBool(e.blobId.has_value());
            if (e.blobId) buf.writeUnsignedInt64(*e.blobId);
        }
        return std::move(buf.mBuffer);
    };

    SubChunkEntryData okData{
        .coord              = SubChunkCoord{0, 10, 1, 20},
        .result             = kSubChunkResultSuccess,
        .serializedSubChunk = std::string("\x09\x01\x02", 3),
    };
    SubChunkEntryData okAir{
        .coord  = SubChunkCoord{0, 10, 2, 20},
        .result = kSubChunkResultSuccessAllAir,
    };
    SubChunkEntryData failedEntry{
        .coord  = SubChunkCoord{0, 10, 3, 20},
        .result = 2u, // ChunkNotFound / non-success
    };

    // All-valid SubChunkPacket -> Accepted
    std::string const allValidSub = buildSubChunk(false, 0, 10, 0, 20, {okData, okAir});
    auto const        resAllValid = filterTerrainPacket(PacketIds::SubChunkPacket, allValidSub);
    EXPECT_EQ(resAllValid.status, TerrainFilterStatus::Accepted);
    EXPECT_EQ(resAllValid.dimension, std::optional<int32_t>{0});
    EXPECT_EQ(resAllValid.droppedSubChunks, 0u);
    ASSERT_EQ(resAllValid.subChunkCoords.size(), 2u);
    EXPECT_EQ(resAllValid.subChunkCoords[0], okData.coord);
    EXPECT_EQ(resAllValid.subChunkCoords[1], okAir.coord);

    // Partial-failed SubChunkPacket -> Filtered & re-encoded
    std::string const partialSub = buildSubChunk(false, 0, 10, 0, 20, {okData, failedEntry, okAir});
    auto const        resPartial = filterTerrainPacket(PacketIds::SubChunkPacket, partialSub);
    EXPECT_EQ(resPartial.status, TerrainFilterStatus::Filtered);
    EXPECT_EQ(resPartial.dimension, std::optional<int32_t>{0});
    EXPECT_EQ(resPartial.droppedSubChunks, 1u);
    ASSERT_EQ(resPartial.subChunkCoords.size(), 2u);
    ASSERT_FALSE(resPartial.filteredPayload.empty());

    DecodedSubChunkPacket reparsed;
    ASSERT_TRUE(parseSubChunkPacket(resPartial.filteredPayload, reparsed));
    EXPECT_FALSE(reparsed.cacheEnabled);
    EXPECT_EQ(reparsed.dimension, 0);
    EXPECT_EQ(reparsed.centerX, 10);
    EXPECT_EQ(reparsed.centerY, 0);
    EXPECT_EQ(reparsed.centerZ, 20);
    ASSERT_EQ(reparsed.entries.size(), 2u);
    EXPECT_EQ(reparsed.entries[0].coord, okData.coord);
    EXPECT_EQ(reparsed.entries[1].coord, okAir.coord);

    // All-failed SubChunkPacket -> DegradedInvalid
    std::string const allFailedSub = buildSubChunk(false, 0, 10, 0, 20, {failedEntry});
    EXPECT_EQ(
        filterTerrainPacket(PacketIds::SubChunkPacket, allFailedSub).status,
        TerrainFilterStatus::DegradedInvalid
    );

    // Blob-dependent SubChunkPacket (cacheEnabled=true)
    std::string const cachedSub = buildSubChunk(true, 0, 10, 0, 20, {okData});
    EXPECT_EQ(
        filterTerrainPacket(PacketIds::SubChunkPacket, cachedSub).status,
        TerrainFilterStatus::DegradedBlobDependent
    );

    // Blob-dependent SubChunkPacket (entry has blobId without serializedSubChunk)
    SubChunkEntryData blobOnly{
        .coord  = SubChunkCoord{0, 10, 1, 20},
        .result = kSubChunkResultSuccess,
        .blobId = uint64_t{0x123456789abcdef0ull},
    };
    std::string const blobOnlySub = buildSubChunk(false, 0, 10, 0, 20, {blobOnly});
    EXPECT_EQ(
        filterTerrainPacket(PacketIds::SubChunkPacket, blobOnlySub).status,
        TerrainFilterStatus::DegradedBlobDependent
    );

    // Invalid / truncated SubChunkPacket -> DegradedInvalid, and parseSubChunkPacket preserves caller out
    EXPECT_EQ(
        filterTerrainPacket(PacketIds::SubChunkPacket, std::string_view("\x00\x00", 2)).status,
        TerrainFilterStatus::DegradedInvalid
    );
    DecodedSubChunkPacket preserved;
    preserved.dimension = 99;
    EXPECT_FALSE(parseSubChunkPacket(std::string_view("\x00\x00", 2), preserved));
    EXPECT_EQ(preserved.dimension, 99);
}

[[nodiscard]] bool isValidUtf8(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        auto const b0 = static_cast<std::uint8_t>(s[i]);
        if (b0 <= 0x7Fu) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 >= s.size() || (static_cast<std::uint8_t>(s[i + 1]) & 0xC0u) != 0x80u) return false;
            i += 2;
            continue;
        }
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2 >= s.size()) return false;
            auto const b1 = static_cast<std::uint8_t>(s[i + 1]);
            auto const b2 = static_cast<std::uint8_t>(s[i + 2]);
            bool const b1Ok = b0 == 0xE0u ? (b1 >= 0xA0u && b1 <= 0xBFu)
                            : b0 == 0xEDu ? (b1 >= 0x80u && b1 <= 0x9Fu)
                                          : ((b1 & 0xC0u) == 0x80u);
            if (!b1Ok || (b2 & 0xC0u) != 0x80u) return false;
            i += 3;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3 >= s.size()) return false;
            auto const b1 = static_cast<std::uint8_t>(s[i + 1]);
            auto const b2 = static_cast<std::uint8_t>(s[i + 2]);
            auto const b3 = static_cast<std::uint8_t>(s[i + 3]);
            bool const b1Ok = b0 == 0xF0u ? (b1 >= 0x90u && b1 <= 0xBFu)
                            : b0 == 0xF4u ? (b1 >= 0x80u && b1 <= 0x8Fu)
                                          : ((b1 & 0xC0u) == 0x80u);
            if (!b1Ok || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] std::string repeatUtf8(std::string_view unit, std::size_t count) {
    std::string out;
    out.reserve(unit.size() * count);
    for (std::size_t i = 0; i < count; ++i) out.append(unit);
    return out;
}

[[nodiscard]] std::string buildStartGameEnvironmentPayload(
    int32_t  playerGameType,
    int32_t  levelGameType,
    uint64_t seed             = 7ULL,
    int32_t  dayCycleStopTime = -1,
    float    rainLevel        = 0.25f,
    float    lightningLevel   = 0.5f
) {
    ByteBuffer buf;
    buf.writeVarInt64(-1);
    buf.writeUnsignedVarInt64(1ULL);
    buf.writeVarInt(playerGameType);
    buf.writeFloat(1.0f);
    buf.writeFloat(64.0f);
    buf.writeFloat(-2.0f);
    buf.writeFloat(0.0f);
    buf.writeFloat(90.0f);
    buf.writeUnsignedInt64(seed);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeString("minecraft:plains");
    buf.writeVarInt(0);
    buf.writeVarInt(1);
    buf.writeVarInt(levelGameType);
    buf.writeBool(false);
    buf.writeVarInt(2);
    buf.writeVarInt(0);
    buf.writeVarInt(64);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeVarInt(dayCycleStopTime);
    buf.writeUnsignedVarInt(0u);
    buf.writeBool(false);
    buf.writeString("");
    buf.writeFloat(rainLevel);
    buf.writeFloat(lightningLevel);
    buf.writeUnsignedVarInt(0u);
    return std::move(buf.mBuffer);
}

TEST(Utf8TruncateTest, TruncatesOnCodePointBoundariesAndStripsInvalidSequences) {
    using core::utils::truncateUtf8Bytes;

    // Empty / zero budget
    EXPECT_EQ(truncateUtf8Bytes("", 256), "");
    EXPECT_EQ(truncateUtf8Bytes("abc", 0), "");

    // ASCII around SSO (22) and 255/256/257 byte boundaries
    std::string const ascii260(260, 'x');
    for (std::size_t maxBytes : {std::size_t{22}, std::size_t{255}, std::size_t{256}, std::size_t{257}}) {
        auto const res = truncateUtf8Bytes(ascii260, maxBytes);
        EXPECT_TRUE(isValidUtf8(res));
        EXPECT_EQ(res.size(), maxBytes);
    }

    // 2-byte UTF-8 (é = 0xC3 0xA9) around SSO (22) and 255/256/257
    std::string const twoByte260 = repeatUtf8("\xC3\xA9", 130);
    for (auto const [maxBytes, expectedLen] :
         std::array<std::pair<std::size_t, std::size_t>, 4>{{{22, 22}, {255, 254}, {256, 256}, {257, 256}}}) {
        auto const res = truncateUtf8Bytes(twoByte260, maxBytes);
        EXPECT_TRUE(isValidUtf8(res));
        EXPECT_LE(res.size(), maxBytes);
        EXPECT_EQ(res.size(), expectedLen);
    }

    // 3-byte UTF-8 (Chinese "中" = 0xE4 0xB8 0xAD) around SSO (22) and 255/256/257
    std::string const zh258 = repeatUtf8("\xE4\xB8\xAD", 86);
    for (auto const [maxBytes, expectedLen] :
         std::array<std::pair<std::size_t, std::size_t>, 4>{{{22, 21}, {255, 255}, {256, 255}, {257, 255}}}) {
        auto const res = truncateUtf8Bytes(zh258, maxBytes);
        EXPECT_TRUE(isValidUtf8(res));
        EXPECT_LE(res.size(), maxBytes);
        EXPECT_EQ(res.size(), expectedLen);
    }
    std::string const zhOffset = "a" + zh258;
    for (auto const [maxBytes, expectedLen] :
         std::array<std::pair<std::size_t, std::size_t>, 4>{{{22, 22}, {255, 253}, {256, 256}, {257, 256}}}) {
        auto const res = truncateUtf8Bytes(zhOffset, maxBytes);
        EXPECT_TRUE(isValidUtf8(res));
        EXPECT_LE(res.size(), maxBytes);
        EXPECT_EQ(res.size(), expectedLen);
    }

    // 4-byte UTF-8 (emoji 😀 = 0xF0 0x9F 0x98 0x80) around SSO (22) and 255/256/257
    std::string const emoji260 = repeatUtf8("\xF0\x9F\x98\x80", 65);
    for (auto const [maxBytes, expectedLen] :
         std::array<std::pair<std::size_t, std::size_t>, 4>{{{22, 20}, {255, 252}, {256, 256}, {257, 256}}}) {
        auto const res = truncateUtf8Bytes(emoji260, maxBytes);
        EXPECT_TRUE(isValidUtf8(res));
        EXPECT_LE(res.size(), maxBytes);
        EXPECT_EQ(res.size(), expectedLen);
    }

    // Strips invalid UTF-8 sequences: stray continuation, overlongs, surrogate, > U+10FFFF, truncated tail
    std::string_view const dirty(
        "A\x80"
        "\xC0\xAF"
        "\xE0\x80\xAF"
        "\xED\xA0\x80"
        "\xF4\x90\x80\x80"
        "B"
        "\xE4\xB8"
        "\xF0\x9F\x98"
    );
    auto const cleaned = truncateUtf8Bytes(dirty, 64);
    EXPECT_TRUE(isValidUtf8(cleaned));
    EXPECT_LE(cleaned.size(), 64u);
    EXPECT_EQ(cleaned, "AB");
}

TEST(WorldConfigurationTest, SanitizesWorldDisplayNameAndValidatesReplayWorldSpec) {
    using core::utils::sanitizeWorldDisplayName;

    EXPECT_EQ(sanitizeWorldDisplayName(""), "Playback Replay");
    EXPECT_EQ(sanitizeWorldDisplayName("   "), "Playback Replay");
    EXPECT_EQ(sanitizeWorldDisplayName("\x01\x1F\x7F"), "Playback Replay");
    EXPECT_EQ(sanitizeWorldDisplayName("."), "Playback Replay");
    EXPECT_EQ(sanitizeWorldDisplayName(".."), "Playback Replay");
    EXPECT_EQ(sanitizeWorldDisplayName(" . "), "Playback Replay");
    EXPECT_EQ(sanitizeWorldDisplayName(" .. "), "Playback Replay");
    EXPECT_EQ(sanitizeWorldDisplayName("  \tHello\r\nWorld\x7F  "), "Hello  World");
    EXPECT_EQ(sanitizeWorldDisplayName("\xE4\xB8\x96\xE7\x95\x8C/a\\b"), "\xE4\xB8\x96\xE7\x95\x8C/a\\b");

    // Trailing space revealed by truncation is trimmed cleanly.
    std::string const spacedCutoff = std::string(255, 'a') + " \xE4\xB8\xAD";
    auto const        trimmedCut   = sanitizeWorldDisplayName(spacedCutoff, 256);
    EXPECT_TRUE(isValidUtf8(trimmedCut));
    EXPECT_EQ(trimmedCut.size(), 255u);

    WorldConfigurationStore store;
    std::string             error;
    std::string const       validLevelId = core::replay::createReplayWorldId();

    LaunchWorldRequest longReq;
    longReq.levelId   = validLevelId;
    longReq.worldName = "  \x07\xE4\xB8\xAD/\\_" + repeatUtf8("\xF0\x9F\x98\x80", 70);
    auto const spec   = store.buildReplayWorldSpec(longReq, &error);
    ASSERT_TRUE(spec.has_value());
    EXPECT_TRUE(error.empty());
    EXPECT_TRUE(isValidUtf8(spec->levelName));
    EXPECT_LE(spec->levelName.size(), 256u);
    EXPECT_EQ(spec->levelName, sanitizeWorldDisplayName(longReq.worldName, 256));

    LaunchWorldRequest dotNameReq;
    dotNameReq.levelId   = validLevelId;
    dotNameReq.worldName = "..";
    auto const dotSpec   = store.buildReplayWorldSpec(dotNameReq, &error);
    ASSERT_TRUE(dotSpec.has_value());
    EXPECT_EQ(dotSpec->levelName, "Playback Replay");

    LaunchWorldRequest invalidIdReq;
    invalidIdReq.levelId   = "not-a-replay-world";
    invalidIdReq.worldName = "Valid Name";
    EXPECT_FALSE(store.buildReplayWorldSpec(invalidIdReq, &error).has_value());
    EXPECT_FALSE(error.empty());
}

TEST(SessionCapHelpersTest, EvaluatesDefaultsExportGuardChangesAndPoppableScreens) {
    game::SessionState const defaults{};
    EXPECT_EQ(defaults.gameType, -1);
    EXPECT_FALSE(playback::core::replay::isNonSpectatorSession(defaults));
    EXPECT_FALSE(playback::core::replay::isNonSpectatorInteractiveSession(defaults, game::SimulationMode{}));

    game::SessionState creative{};
    creative.inWorld         = true;
    creative.playerAvailable = true;
    creative.gameType        = 1;
    EXPECT_TRUE(playback::core::replay::isNonSpectatorInteractiveSession(creative, game::SimulationMode{}));
    EXPECT_FALSE(
        playback::core::replay::isNonSpectatorInteractiveSession(creative, game::SimulationMode{.exportTimeline = true})
    );

    game::SessionState survival = creative;
    survival.gameType           = 0;
    EXPECT_TRUE(playback::core::replay::isNonSpectatorInteractiveSession(survival, game::SimulationMode{}));
    EXPECT_FALSE(
        playback::core::replay::isNonSpectatorInteractiveSession(survival, game::SimulationMode{.exportTimeline = true})
    );

    game::SessionState spectator = creative;
    spectator.gameType           = 6;
    EXPECT_FALSE(playback::core::replay::isNonSpectatorSession(spectator));
    EXPECT_FALSE(playback::core::replay::isNonSpectatorInteractiveSession(spectator, game::SimulationMode{}));

    game::SessionState base{};
    EXPECT_FALSE(playback::core::replay::hasSessionStateChanged(base, base));
    auto checkChanged = [&](auto mutate) {
        game::SessionState copy = base;
        mutate(copy);
        EXPECT_TRUE(playback::core::replay::hasSessionStateChanged(base, copy));
    };
    checkChanged([](auto& s) { s.guard.generation = 1; });
    checkChanged([](auto& s) { s.networkReady = true; });
    checkChanged([](auto& s) { s.inWorld = true; });
    checkChanged([](auto& s) { s.inServer = true; });
    checkChanged([](auto& s) { s.playerAvailable = true; });
    checkChanged([](auto& s) { s.worldReady = true; });
    checkChanged([](auto& s) { s.screenOpen = true; });
    checkChanged([](auto& s) { s.screenName = "hud_screen"; });
    checkChanged([](auto& s) { s.waitingForDimensionAck = true; });
    checkChanged([](auto& s) { s.leaveDone = true; });
    checkChanged([](auto& s) { s.localRuntimeId = 42ULL; });
    checkChanged([](auto& s) { s.gameType = 0; });
    checkChanged([](auto& s) { s.replayPreview = true; });
    checkChanged([](auto& s) { s.levelId = "world_1"; });
    checkChanged([](auto& s) { s.worldName = "My World"; });

    EXPECT_TRUE(playback::core::replay::isReturnToStartPoppableScreen("play_screen"));
    EXPECT_TRUE(playback::core::replay::isReturnToStartPoppableScreen("ui://./hbui/index.html"));
    EXPECT_TRUE(playback::core::replay::isReturnToStartPoppableScreen("ui://./hbui/index.html#/play"));
    EXPECT_FALSE(playback::core::replay::isReturnToStartPoppableScreen("start_screen"));
    EXPECT_FALSE(playback::core::replay::isReturnToStartPoppableScreen("hud_screen"));
    EXPECT_FALSE(playback::core::replay::isReturnToStartPoppableScreen(""));
}

TEST(WorldConfigurationTest, DimensionDefinitionPlanIncludesModifiedVanillaWhileCustomPlanStaysNonVanilla) {
    WorldConfigurationStore store;
    std::string             error;

    std::array<DimensionProfile, 3> const defaultVanilla{{
        {0, "", {-64, 320}},
        {1, "", {0, 128}},
        {2, "", {0, 256}},
    }};
    ASSERT_TRUE(store.applyRecordedDimensions(defaultVanilla, &error));
    EXPECT_TRUE(store.dimensionDefinitionPlan().empty());
    EXPECT_TRUE(store.customRegistrationPlan().empty());

    std::array<DimensionProfile, 4> const mixed{{
        {0, "", {-64, 384}},
        {1, "minecraft:nether", {0, 128}},
        {2, "", {0, 256}},
        {kFirstCustomDimensionId, "test:sky", {-64, 256}},
    }};
    ASSERT_TRUE(store.applyRecordedDimensions(mixed, &error));

    auto const defPlan = store.dimensionDefinitionPlan();
    ASSERT_EQ(defPlan.size(), 2u);
    EXPECT_EQ(defPlan[0].dimensionId, 0);
    EXPECT_EQ(defPlan[0].bounds.maxY, 384);
    EXPECT_EQ(defPlan[1].dimensionId, kFirstCustomDimensionId);
    EXPECT_EQ(defPlan[1].name, "test:sky");

    auto const customPlan = store.customRegistrationPlan();
    ASSERT_EQ(customPlan.size(), 1u);
    EXPECT_GE(customPlan[0].dimensionId, 3);
    EXPECT_EQ(customPlan[0].dimensionId, kFirstCustomDimensionId);

    std::array<DimensionProfile, 1> const modifiedEnd{{
        {2, "", {0, 320}},
    }};
    ASSERT_TRUE(store.applyRecordedDimensions(modifiedEnd, &error));
    auto const defPlanWithEnd = store.dimensionDefinitionPlan();
    ASSERT_EQ(defPlanWithEnd.size(), 3u);
    EXPECT_EQ(defPlanWithEnd[0].dimensionId, 0);
    EXPECT_EQ(defPlanWithEnd[1].dimensionId, 2);
    EXPECT_EQ(defPlanWithEnd[1].bounds.maxY, 320);
    EXPECT_EQ(defPlanWithEnd[2].dimensionId, kFirstCustomDimensionId);
    EXPECT_EQ(store.customRegistrationPlan().size(), 1u);
}

TEST(PacketCodecTest, ParseStartGameEnvironmentCapturesWorldDefaultGameTypeSeparately) {
    {
        auto const payload = buildStartGameEnvironmentPayload(/*playerGameType=*/6, /*levelGameType=*/1);
        auto const id      = parseStartGameIdentity(payload);
        ASSERT_TRUE(id.has_value());
        EXPECT_EQ(id->gameType, 6);

        StartGameEnvironmentValues env;
        ASSERT_TRUE(parseStartGameEnvironment(payload, env));
        EXPECT_EQ(env.worldDefaultGameType, 1);
        EXPECT_EQ(env.randomSeed, 7);
        EXPECT_FALSE(env.daylightLocked);
        EXPECT_NEAR(env.rainLevel, 0.25f, 1e-4f);
        EXPECT_NEAR(env.lightningLevel, 0.5f, 1e-4f);
    }
    {
        auto const payload = buildStartGameEnvironmentPayload(/*playerGameType=*/5, /*levelGameType=*/2, 99ULL, 6000);
        auto const id      = parseStartGameIdentity(payload);
        ASSERT_TRUE(id.has_value());
        EXPECT_EQ(id->gameType, 5);

        StartGameEnvironmentValues env;
        ASSERT_TRUE(parseStartGameEnvironment(payload, env));
        EXPECT_EQ(env.worldDefaultGameType, 2);
        EXPECT_EQ(resolvePlayerGameType(id->gameType, env.worldDefaultGameType), 2);
        EXPECT_TRUE(env.daylightLocked);
    }
    {
        StartGameEnvironmentValues preserved;
        preserved.worldDefaultGameType = 2;
        EXPECT_FALSE(parseStartGameEnvironment(std::string_view{"\x01\x02", 2}, preserved));
        EXPECT_EQ(preserved.worldDefaultGameType, 2);
    }
}

} // namespace
} // namespace playback::core::protocol
