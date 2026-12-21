#include "fakes/FakeGame.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/LocalPlayerRemap.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/protocol/PacketCodec.h"
#include "testing/test_framework.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::core::recording {
namespace {

using core::format::ByteBuffer;

constexpr std::optional<uint32_t> kSupportedModes[]{std::nullopt, 0u, 1u, 2u, 3u, 4u, 5u};

constexpr std::array<uint8_t, 16> kLocalUuid{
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

constexpr std::array<uint8_t, 16> kOtherUuid{
    0x20,
    0x21,
    0x22,
    0x23,
    0x24,
    0x25,
    0x46,
    0x27,
    0x88,
    0x29,
    0x2a,
    0x2b,
    0x2c,
    0x2d,
    0x2e,
    0x2f,
};


[[nodiscard]] std::string buildStartGamePayload(int64_t uniqueId, uint64_t runtimeId) {
    ByteBuffer buf;
    buf.writeVarInt64(uniqueId);
    buf.writeUnsignedVarInt64(runtimeId);
    buf.writeVarInt(0);
    buf.writeFloat(0.0f);
    buf.writeFloat(64.0f);
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    return std::move(buf.mBuffer);
}

[[nodiscard]] std::string buildPlayerListAddPayload(
    std::array<uint8_t, 16> const& uuid,
    int64_t                        uniqueId,
    std::string_view               name,
    std::string_view               tail
) {
    ByteBuffer buf;
    buf.writeUnsignedVarInt(1u);
    buf.writeByte(1u);
    buf.writeByte(0u);
    buf.write(uuid.data(), uuid.size());
    buf.writeVarInt64(uniqueId);
    buf.writeString(name);
    if (!tail.empty()) {
        buf.write(tail.data(), tail.size());
    }
    return std::move(buf.mBuffer);
}

[[nodiscard]] std::string
buildPlayerSkinPayload(std::array<uint8_t, 16> const& uuid, bool trusted, std::string_view tail) {
    ByteBuffer buf;
    buf.write(uuid.data(), uuid.size());
    buf.writeByte(trusted ? 1u : 0u);
    if (!tail.empty()) {
        buf.write(tail.data(), tail.size());
    }
    return std::move(buf.mBuffer);
}

namespace P                                    = protocol::PacketIds;
using Uuid                                     = std::array<uint8_t, 16>;
constexpr auto                        kTargetU = protocol::kRecordedPlayerUniqueId;
constexpr auto                        kTargetR = protocol::kRecordedPlayerRuntimeId;
constexpr auto                        kTargetG = protocol::kSyntheticRecordedPlayerUuid;
constexpr protocol::LocalPlayerRemapSpec kSpec{42, 7, kLocalUuid, kTargetU, kTargetR, kTargetG};

void writeVec3(ByteBuffer& buf) {
    buf.writeFloat(1.25f);
    buf.writeFloat(64.0f);
    buf.writeFloat(-2.5f);
}

std::string actorLink(int64_t ridden, int64_t rider) {
    ByteBuffer buf;
    buf.writeVarInt64(ridden);
    buf.writeVarInt64(rider);
    buf.writeByte(1);
    buf.writeBool(true);
    buf.writeBool(false);
    buf.writeFloat(0.25f);
    return std::move(buf.mBuffer);
}

std::string trade(int64_t entity, int64_t player) {
    ByteBuffer buf;
    buf.writeByte(3);
    buf.writeByte(15);
    buf.writeVarInt(-1);
    buf.writeVarInt(2);
    buf.writeVarInt64(entity);
    buf.writeVarInt64(player);
    buf.writeString("Trader");
    buf.writeBool(true);
    buf.writeBool(false);
    buf.write("\x0a\x00\x00", 3); // empty network NBT compound
    return std::move(buf.mBuffer);
}

std::string wireFixture(uint16_t id, bool mapped) {
    auto const  uid  = mapped ? kTargetU : int64_t{42};
    auto const  rid  = mapped ? kTargetR : uint64_t{7};
    ByteBuffer  buf;
    switch (id) {
    case P::RemoveActor:
        buf.writeVarInt64(uid);
        break;
    case P::MobEffect:
        buf.writeUnsignedVarInt64(rid);
        buf.writeByte(1);
        buf.writeVarInt(3);
        buf.writeVarInt(2);
        buf.writeBool(true);
        buf.writeVarInt(300);
        buf.writeUnsignedVarInt64(400);
        buf.writeBool(false);
        break;
    case P::UpdateAttributes:
        buf.writeUnsignedVarInt64(rid);
        buf.writeUnsignedVarInt(0);
        buf.writeUnsignedVarInt64(400);
        break;
    case P::PlayerAction:
        buf.writeUnsignedVarInt64(rid);
        buf.writeVarInt(0);
        for (int x : {1, 2}) {
            buf.writeVarInt(x);
            buf.writeUnsignedVarInt(64);
            buf.writeVarInt(-5);
        }
        buf.writeVarInt(1);
        break;
    case P::SetActorData:
        buf.writeUnsignedVarInt64(rid);
        for (int i = 0; i < 3; ++i) buf.writeUnsignedVarInt(0); // metadata, int and float properties
        buf.writeUnsignedVarInt64(400);
        break;
    case P::SetActorMotion:
        buf.writeUnsignedVarInt64(rid);
        writeVec3(buf);
        buf.writeUnsignedVarInt64(400);
        break;
    case P::SetActorLink:
        return actorLink(99, uid);
    case P::Respawn:
        writeVec3(buf);
        buf.writeByte(1);
        buf.writeUnsignedVarInt64(rid);
        break;
    case P::UpdateTrade:
        return trade(99, uid);
    case P::SpawnParticleEffect:
        buf.writeByte(2);
        buf.writeVarInt64(uid);
        writeVec3(buf);
        buf.writeString("minecraft:basic_flame_particle");
        buf.writeBool(false);
        break;
    case P::UpdatePlayerGameType:
        buf.writeVarInt(1);
        buf.writeVarInt64(uid);
        buf.writeUnsignedVarInt64(400);
        break;
    case P::UpdateAbilitiesPacket:
        buf.writeUnsignedInt64(static_cast<uint64_t>(uid));
        buf.writeByte(1);
        buf.writeByte(0);
        buf.writeByte(0); // no layers
        break;
    case P::Emote:
        buf.writeUnsignedVarInt64(rid);
        buf.writeString("01234567-89ab-cdef-0123-456789abcdef");
        buf.writeUnsignedVarInt(200);
        buf.writeString(mapped ? "" : "123456789");
        buf.writeString(mapped ? "" : "platform");
        buf.writeByte(1);
        break;
    case P::EmoteList:
        buf.writeUnsignedVarInt64(rid);
        buf.writeUnsignedVarInt(1);
        buf.write(kOtherUuid.data(), kOtherUuid.size());
        break;
    case P::MotionPredictionHints:
        buf.writeUnsignedVarInt64(rid);
        writeVec3(buf);
        buf.writeBool(true);
        break;
    case P::MovementEffect:
        buf.writeUnsignedVarInt64(rid);
        buf.writeUnsignedVarInt(0);
        buf.writeUnsignedVarInt(20);
        buf.writeUnsignedVarInt64(400);
        break;
    case P::TakeItemActor:
        buf.writeUnsignedVarInt64(88);
        buf.writeUnsignedVarInt64(rid);
        break;
    case P::TriggerAnimation:
        buf.writeString("animation.player.attack.rotations");
        buf.writeString("default");
        buf.writeString("query.is_on_ground");
        buf.writeUnsignedInt(0x01020304);
        buf.writeString("controller.animation.player.root");
        buf.writeFloat(0.25f);
        buf.writeUnsignedVarInt(4);
        buf.writeUnsignedVarInt64(88);
        buf.writeUnsignedVarInt64(rid);
        buf.writeUnsignedVarInt64(66);
        buf.writeUnsignedVarInt64(rid);
        break;
    default: return {};
    }
    return std::move(buf.mBuffer);
}

void expectRemap(uint16_t id, std::string const& input, std::string const& expected) {
    auto const result = protocol::remapLocalPlayerPacket(id, input, kSpec);
    ASSERT_EQ(result.status, protocol::LocalPlayerRemapStatus::Remapped);
    EXPECT_EQ(result.payload, expected);
}

TEST(LocalPlayerRemapParityTest, All18WirePacketsRemapOnlyIdentityAndLocalEmotePrivacy) {
    auto                  miss  = kSpec;
    miss.sourceUniqueId         = 1234;
    miss.sourceRuntimeId        = 5678;
    miss.sourceUuid             = Uuid{};
    std::size_t count = 0;
    int nativeCalls = 0;
    protocol::NativeLocalPlayerRemapFn native = [&](auto, auto, auto const&, auto) {
        ++nativeCalls;
        return protocol::LocalPlayerRemapResult{protocol::LocalPlayerRemapStatus::Unsupported, {}};
    };
    for (auto const& entry : kLocalPlayerRemapPackets) {
        if (entry.requiresNativeCodec) continue;
        ++count;
        auto const id    = entry.packetId;
        auto const input = wireFixture(id, false);
        ASSERT_FALSE(input.empty());
        expectRemap(id, input, wireFixture(id, true));
        for (auto mode : kSupportedModes) {
            auto const withAdapter = protocol::remapLocalPlayerPacket(id, input, kSpec, mode, native);
            EXPECT_TRUE(withAdapter.remapped());
            EXPECT_EQ(withAdapter.payload, wireFixture(id, true));
        }
        EXPECT_EQ(protocol::remapLocalPlayerPacket(id, input, miss).status, protocol::LocalPlayerRemapStatus::NotMatched);
        EXPECT_EQ(protocol::remapLocalPlayerPacket(id, input, {}).status, protocol::LocalPlayerRemapStatus::SourceUnresolved);
        for (auto mode : {6u, 99u}) {
            auto const result = protocol::remapLocalPlayerPacket(id, input, kSpec, mode, native);
            EXPECT_EQ(result.status, protocol::LocalPlayerRemapStatus::Unsupported);
            EXPECT_TRUE(result.payload.empty());
        }
    }
    EXPECT_EQ(count, 18u);
    EXPECT_EQ(nativeCalls, 0);
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::SetTime, "payload", kSpec).status,
        protocol::LocalPlayerRemapStatus::NotApplicable
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::MovePlayer, "payload", kSpec).status,
        protocol::LocalPlayerRemapStatus::NotApplicable
    );
}

std::string linkedActor(int64_t rider) {
    ByteBuffer buf;
    buf.writeVarInt64(-3001);
    buf.writeUnsignedVarInt64(6001);
    buf.writeString("minecraft:pig");
    writeVec3(buf);
    for (int i = 0; i < 7; ++i) buf.writeFloat(0); // velocity, rotation, head and body yaw
    for (int i = 0; i < 4; ++i) buf.writeUnsignedVarInt(0); // attributes, metadata, int/float properties
    buf.writeUnsignedVarInt(1);
    return buf.mBuffer + actorLink(-3001, rider);
}

std::string nativeFixture(uint16_t id) {
    ByteBuffer buf;
    switch (id) {
    case P::StartGame: return buildStartGamePayload(42, 7);
    case P::AddPlayer:
        return protocol::encodeMinimalAddPlayer({.uuid = kLocalUuid, .runtimeId = 7, .uniqueId = 42});
    case P::AddActor: return linkedActor(42);
    case P::PlayerList: return buildPlayerListAddPayload(kLocalUuid, 42, "Local", "");
    case P::PlayerSkin: return buildPlayerSkinPayload(kLocalUuid, false, "skin");
    case P::LevelSoundEvent:
        buf.writeUnsignedVarInt(1);
        writeVec3(buf);
        buf.writeVarInt(-1);
        buf.writeString("minecraft:player");
        buf.writeBool(false);
        buf.writeBool(false);
        buf.writeUnsignedInt64(42);
        break;
    case P::BossEvent:
        buf.writeVarInt64(99);
        buf.writeUnsignedVarInt(1); // register player
        buf.writeVarInt64(42);
        break;
    case P::SetScore:
    case P::SetScoreboardIdentity:
        buf.writeByte(0);
        buf.writeUnsignedVarInt(1);
        buf.writeVarInt64(99);
        if (id == P::SetScore) {
            buf.writeString("kills");
            buf.writeUnsignedInt(10);
            buf.writeByte(1); // player
        }
        buf.writeVarInt64(42);
        break;
    case P::PlayerLocation:
        buf.writeUnsignedInt(0);
        buf.writeVarInt64(42);
        writeVec3(buf);
        break;
    case P::ActorEvent:
        buf.writeUnsignedVarInt64(7);
        buf.writeByte(1);
        buf.writeVarInt(0);
        break;
    case P::Animate:
        buf.writeByte(1);
        buf.writeUnsignedVarInt64(7);
        buf.writeFloat(0);
        buf.writeBool(false);
        break;
    case P::PlayerEquipment:
    case P::MobArmorEquipment:
        buf.writeUnsignedVarInt64(7);
        for (int i = 0; i < (id == P::PlayerEquipment ? 1 : 5); ++i) buf.writeUnsignedInt64(0);
        if (id == P::PlayerEquipment) buf.write("\0\0\0", 3);
        break;
    case P::PlayerUpdateEntityOverridesPacket:
        buf.writeVarInt64(42);
        buf.writeUnsignedVarInt(0);
        buf.writeByte(0);
        break;
    default: return {};
    }
    return std::move(buf.mBuffer);
}

TEST(LocalPlayerRemapParityTest, All15NativePacketsRequireAdapterAndForwardOriginalBytes) {
    using Status = protocol::LocalPlayerRemapStatus;
    constexpr std::array<uint16_t, 15> ids{
        P::StartGame, P::AddPlayer, P::AddActor, P::ActorEvent, P::PlayerEquipment, P::MobArmorEquipment,
        P::Animate, P::PlayerList, P::BossEvent, P::PlayerSkin, P::SetScore, P::SetScoreboardIdentity,
        P::LevelSoundEvent, P::PlayerUpdateEntityOverridesPacket, P::PlayerLocation
    };
    game::fake::ScopedFakeContext ctx;
    auto const native = game::fake::nativeRemap(ctx);
    for (auto id : ids) {
        ASSERT_TRUE(isNativeLocalPlayerRemapPacket(id));
        auto const input = nativeFixture(id);
        ASSERT_FALSE(input.empty());
        if (id == P::AddActor) {
            auto const header = protocol::parseAddActorHeader(input);
            ASSERT_TRUE(header.has_value());
            EXPECT_EQ(header->uniqueId, -3001);
            EXPECT_EQ(header->runtimeId, 6001u);
        }
        auto const absent = protocol::remapLocalPlayerPacket(id, input, kSpec);
        EXPECT_EQ(absent.status, Status::Unsupported);
        EXPECT_TRUE(absent.payload.empty());

        std::vector<std::optional<uint32_t>> calls;
        auto const expected = id == P::AddActor ? linkedActor(kTargetU) : std::string("native result");
        game::fake::RecordingInputs inputs;
        inputs.nativeRemap = [&](auto packetId, auto bytes, auto const& spec, auto mode) {
            calls.push_back(mode);
            EXPECT_EQ(packetId, id);
            EXPECT_EQ(bytes, input);
            EXPECT_EQ(spec.sourceUniqueId, kSpec.sourceUniqueId);
            EXPECT_EQ(spec.sourceRuntimeId, kSpec.sourceRuntimeId);
            EXPECT_EQ(spec.sourceUuid, kSpec.sourceUuid);
            EXPECT_EQ(spec.targetUniqueId, kSpec.targetUniqueId);
            EXPECT_EQ(spec.targetRuntimeId, kSpec.targetRuntimeId);
            EXPECT_EQ(spec.targetUuid, kSpec.targetUuid);
            return protocol::LocalPlayerRemapResult{Status::Remapped, expected};
        };
        game::fake::setRecordingInputs(ctx, std::move(inputs));
        for (auto mode : kSupportedModes) {
            auto const result = protocol::remapLocalPlayerPacket(id, input, kSpec, mode, native);
            EXPECT_EQ(result.status, Status::Remapped);
            EXPECT_EQ(result.payload, expected);
        }
        EXPECT_EQ(protocol::remapLocalPlayerPacket(id, input, {}, 0u, native).status, Status::SourceUnresolved);
        for (auto mode : {6u, 99u}) {
            EXPECT_EQ(protocol::remapLocalPlayerPacket(id, input, kSpec, mode, native).status, Status::Unsupported);
        }
        EXPECT_EQ(protocol::remapLocalPlayerPacket(id, {}, kSpec, 0u, native).status, Status::Failed);
        EXPECT_EQ(calls, std::vector<std::optional<uint32_t>>(std::begin(kSupportedModes), std::end(kSupportedModes)));
    }
}

TEST(LocalPlayerRemapParityTest, MinimalAddPlayerCouplesAnyBodyMatchAndPreservesRemoteActors) {
    game::fake::ScopedFakeContext ctx;
    auto const native = game::fake::nativeRemap(ctx);
    auto player = [](int64_t uid, uint64_t rid, Uuid uuid) {
        return protocol::encodeMinimalAddPlayer({.uuid = uuid, .runtimeId = rid, .uniqueId = uid});
    };
    for (auto const& input : {player(42, 88, kOtherUuid), player(99, 7, kOtherUuid), player(99, 88, kLocalUuid)}) {
        auto const result = protocol::remapLocalPlayerPacket(P::AddPlayer, input, kSpec, {}, native);
        ASSERT_TRUE(result.remapped());
        EXPECT_EQ(result.payload, player(kTargetU, kTargetR, kTargetG));
    }
    auto const remote = player(99, 88, kOtherUuid);
    EXPECT_EQ(protocol::remapLocalPlayerPacket(P::AddPlayer, remote, kSpec, {}, native).status,
              protocol::LocalPlayerRemapStatus::NotMatched);
}

TEST(LocalPlayerRemapParityTest, LinksRemapBothEndpointsIndependently) {
    expectRemap(P::SetActorLink, actorLink(42, -99), actorLink(kTargetU, -99));
    expectRemap(P::SetActorLink, actorLink(-99, 42), actorLink(-99, kTargetU));
    expectRemap(P::SetActorLink, actorLink(42, 42), actorLink(kTargetU, kTargetU));
}

TEST(LocalPlayerRemapParityTest, TakeItemFirstIdAndTruncatedWireFields) {
    ByteBuffer expected;
    expected.writeUnsignedVarInt64(kTargetR);
    expected.writeUnsignedVarInt64(88);
    expectRemap(P::TakeItemActor, "\x07\x58", expected.mBuffer);
    for (auto id : {P::Emote, P::TakeItemActor, P::TriggerAnimation, P::Respawn}) {
        auto input = wireFixture(id, false);
        input.pop_back();
        auto const result = protocol::remapLocalPlayerPacket(id, input, kSpec);
        EXPECT_EQ(result.status, protocol::LocalPlayerRemapStatus::Failed);
        EXPECT_TRUE(result.payload.empty());
    }
}

TEST(LocalPlayerRemapTableTest, ConstexprTableHas33StrictlyAscendingUniqueEntries) {
    static_assert(kLocalPlayerRemapPackets.size() == 33);
    static_assert(findLocalPlayerRemapDescriptor(protocol::PacketIds::StartGame) != nullptr);
    static_assert(findLocalPlayerRemapDescriptor(protocol::PacketIds::AddPlayer) != nullptr);
    static_assert(findLocalPlayerRemapDescriptor(protocol::PacketIds::PlayerList) != nullptr);
    static_assert(findLocalPlayerRemapDescriptor(protocol::PacketIds::UpdateTrade) != nullptr);
    static_assert(findLocalPlayerRemapDescriptor(protocol::PacketIds::Emote) != nullptr);
    static_assert(isLocalPlayerRemapPacket(protocol::PacketIds::StartGame));
    static_assert(isLocalPlayerRemapPacket(protocol::PacketIds::UpdateTrade));
    static_assert(isLocalPlayerRemapPacket(protocol::PacketIds::PlayerSkin));
    static_assert(!isLocalPlayerRemapPacket(protocol::PacketIds::MovePlayer));

    std::size_t privacyScrubCount = 0;
    for (std::size_t i = 0; i < kLocalPlayerRemapPackets.size(); ++i) {
        auto const& entry = kLocalPlayerRemapPackets[i];
        ASSERT_NE(entry.name, nullptr);
        EXPECT_NE(entry.name[0], '\0');
        EXPECT_NE(entry.identityMask, kIdentityNone);
        if (i > 0) {
            EXPECT_LT(kLocalPlayerRemapPackets[i - 1].packetId, entry.packetId);
        }

        auto const* found = findLocalPlayerRemapDescriptor(entry.packetId);
        ASSERT_EQ(found, &entry);
        EXPECT_TRUE(isLocalPlayerRemapPacket(entry.packetId));

        bool const expectedPrivacyScrub = entry.packetId == protocol::PacketIds::AddPlayer
                                       || entry.packetId == protocol::PacketIds::PlayerList
                                       || entry.packetId == protocol::PacketIds::Emote;
        EXPECT_EQ(entry.scrubsPrivacyStrings, expectedPrivacyScrub);
        if (entry.scrubsPrivacyStrings) {
            ++privacyScrubCount;
        }
    }
    EXPECT_EQ(privacyScrubCount, 3u);

    constexpr std::array<uint16_t, 6> kNonTargetPackets{
        0u,
        protocol::PacketIds::Disconnect,
        protocol::PacketIds::SetTime,
        protocol::PacketIds::MovePlayer,
        protocol::PacketIds::FullChunkData,
        0xffffu,
    };
    for (uint16_t const packetId : kNonTargetPackets) {
        EXPECT_EQ(findLocalPlayerRemapDescriptor(packetId), nullptr);
        EXPECT_FALSE(isLocalPlayerRemapPacket(packetId));
    }
}

TEST(LocalPlayerRemapHelpersTest, CanRemapRespectsMissingSourceAndIdentityMask) {
    protocol::LocalPlayerRemapSpec const emptySpec{};
    for (auto const& entry : kLocalPlayerRemapPackets) {
        EXPECT_FALSE(canRemapLocalPlayerPacket(entry.packetId, emptySpec));
    }
    EXPECT_FALSE(canRemapLocalPlayerPacket(protocol::PacketIds::StartGame, emptySpec));

    protocol::LocalPlayerRemapSpec uniqueOnly;
    uniqueOnly.sourceUniqueId = int64_t{42};
    for (auto const& entry : kLocalPlayerRemapPackets) {
        EXPECT_EQ(canRemapLocalPlayerPacket(entry.packetId, uniqueOnly), (entry.identityMask & kIdentityUniqueId) != 0);
    }

    protocol::LocalPlayerRemapSpec runtimeOnly;
    runtimeOnly.sourceRuntimeId = uint64_t{7};
    for (auto const& entry : kLocalPlayerRemapPackets) {
        EXPECT_EQ(
            canRemapLocalPlayerPacket(entry.packetId, runtimeOnly),
            (entry.identityMask & kIdentityRuntimeId) != 0
        );
    }

    protocol::LocalPlayerRemapSpec uuidOnly;
    uuidOnly.sourceUuid = kLocalUuid;
    for (auto const& entry : kLocalPlayerRemapPackets) {
        EXPECT_EQ(canRemapLocalPlayerPacket(entry.packetId, uuidOnly), (entry.identityMask & kIdentityUuid) != 0);
    }

    protocol::LocalPlayerRemapSpec fullSpec;
    fullSpec.sourceUniqueId  = int64_t{42};
    fullSpec.sourceRuntimeId = uint64_t{7};
    fullSpec.sourceUuid      = kLocalUuid;
    for (auto const& entry : kLocalPlayerRemapPackets) {
        EXPECT_TRUE(canRemapLocalPlayerPacket(entry.packetId, fullSpec));
        EXPECT_EQ(
            classifyLocalPlayerRemapPrecondition(entry.packetId, emptySpec),
            protocol::LocalPlayerRemapStatus::SourceUnresolved
        );
        EXPECT_EQ(
            classifyLocalPlayerRemapPrecondition(entry.packetId, fullSpec),
            protocol::LocalPlayerRemapStatus::NotMatched
        );
    }
    EXPECT_TRUE(canRemapLocalPlayerPacket(protocol::PacketIds::StartGame, fullSpec));
    EXPECT_TRUE(canRemapLocalPlayerPacket(protocol::PacketIds::UpdateTrade, fullSpec));
    EXPECT_FALSE(canRemapLocalPlayerPacket(protocol::PacketIds::MovePlayer, fullSpec));
    EXPECT_EQ(
        classifyLocalPlayerRemapPrecondition(protocol::PacketIds::MovePlayer, fullSpec),
        protocol::LocalPlayerRemapStatus::NotApplicable
    );
}

TEST(LocalPlayerRemapHelpersTest, RemapIdentityHelpersAndPrivacyScrubbing) {
    protocol::LocalPlayerRemapSpec const emptySpec{};
    int64_t                           uid  = 42;
    uint64_t                          rid  = 7;
    std::array<uint8_t, 16>           uuid = kLocalUuid;

    EXPECT_FALSE(remapUniqueIdIfMatches(uid, emptySpec));
    EXPECT_EQ(uid, 42);
    EXPECT_FALSE(remapRuntimeIdIfMatches(rid, emptySpec));
    EXPECT_EQ(rid, 7u);
    EXPECT_FALSE(remapUuidIfMatches(uuid, emptySpec));
    EXPECT_TRUE(uuid == kLocalUuid);
    EXPECT_FALSE(matchesLocalPlayerIdentity(uid, rid, uuid, emptySpec));

    protocol::LocalPlayerRemapSpec spec;
    spec.sourceUniqueId  = int64_t{42};
    spec.sourceRuntimeId = uint64_t{7};
    spec.sourceUuid      = kLocalUuid;
    spec.targetUniqueId  = protocol::kRecordedPlayerUniqueId;
    spec.targetRuntimeId = protocol::kRecordedPlayerRuntimeId;
    spec.targetUuid      = protocol::kSyntheticRecordedPlayerUuid;

    int64_t                 otherUid  = 99;
    uint64_t                otherRid  = 88;
    std::array<uint8_t, 16> otherUuid = kOtherUuid;
    EXPECT_FALSE(remapUniqueIdIfMatches(otherUid, spec));
    EXPECT_EQ(otherUid, 99);
    EXPECT_FALSE(remapRuntimeIdIfMatches(otherRid, spec));
    EXPECT_EQ(otherRid, 88u);
    EXPECT_FALSE(remapUuidIfMatches(otherUuid, spec));
    EXPECT_TRUE(otherUuid == kOtherUuid);

    EXPECT_TRUE(remapUniqueIdIfMatches(uid, spec));
    EXPECT_EQ(uid, protocol::kRecordedPlayerUniqueId);
    EXPECT_TRUE(remapRuntimeIdIfMatches(rid, spec));
    EXPECT_EQ(rid, protocol::kRecordedPlayerRuntimeId);
    EXPECT_TRUE(remapUuidIfMatches(uuid, spec));
    EXPECT_TRUE(uuid == protocol::kSyntheticRecordedPlayerUuid);

    EXPECT_FALSE(matchesLocalPlayerIdentity(std::nullopt, std::nullopt, std::nullopt, spec));
    EXPECT_FALSE(matchesLocalPlayerIdentity(otherUid, otherRid, otherUuid, spec));
    EXPECT_TRUE(matchesLocalPlayerIdentity(int64_t{42}, std::nullopt, std::nullopt, spec));
    EXPECT_TRUE(matchesLocalPlayerIdentity(std::nullopt, uint64_t{7}, std::nullopt, spec));
    EXPECT_TRUE(matchesLocalPlayerIdentity(std::nullopt, std::nullopt, kLocalUuid, spec));

    std::string emptyName;
    EXPECT_FALSE(scrubPrivacyString(emptyName));
    EXPECT_TRUE(emptyName.empty());

    std::string playerName = "Alice";
    EXPECT_TRUE(scrubPrivacyString(playerName));
    EXPECT_TRUE(playerName.empty());
}

TEST(LocalPlayerRemapIntegrationTest, PassiveWorldCacheRemapsSnapshotAndRetainsOriginals) {
    game::fake::ScopedFakeContext ctx;
    auto const native = game::fake::nativeRemap(ctx);
    PassiveWorldCache     cache;

    std::string const sgPayload     = buildStartGamePayload(42, 7);
    std::string const localPlOrig   = buildPlayerListAddPayload(kLocalUuid, 42, "Local", "pl_tail");
    std::string const otherPlOrig   = buildPlayerListAddPayload(kOtherUuid, 999, "Other", "other_pl");
    std::string const localSkinOrig = buildPlayerSkinPayload(kLocalUuid, false, "skin_tail");
    std::string const otherSkinOrig = buildPlayerSkinPayload(kOtherUuid, true, "other_skin");

    cache.observePacket(protocol::PacketIds::PlayerList, localPlOrig);
    cache.observePacket(protocol::PacketIds::PlayerList, otherPlOrig);
    cache.observePacket(protocol::PacketIds::PlayerSkin, localSkinOrig);
    cache.observePacket(protocol::PacketIds::PlayerSkin, otherSkinOrig);
    auto const unresolved = cache.collectSnapshot({}, {}, {}, native);
    EXPECT_TRUE(unresolved.snapshotGamePackets.empty());
    EXPECT_EQ(unresolved.droppedUnresolvedSnapshotPackets, 4u);
    cache.observePacket(protocol::PacketIds::StartGame, sgPayload);

    auto const absent = cache.collectSnapshot();
    EXPECT_TRUE(absent.snapshotGamePackets.empty());
    EXPECT_EQ(absent.droppedFailedSnapshotPackets, 4u);

    PassiveWorldSnapshot const snap1 = cache.collectSnapshot({}, {}, {}, native);
    EXPECT_EQ(snap1.droppedUnresolvedSnapshotPackets, 0u);
    ASSERT_EQ(snap1.snapshotGamePackets.size(), 4u);
    EXPECT_EQ(snap1.snapshotGamePackets[0].packetId, protocol::PacketIds::PlayerList);
    EXPECT_EQ(snap1.snapshotGamePackets[0].payload, buildPlayerListAddPayload(kTargetG, kTargetU, "Local", "pl_tail"));
    EXPECT_EQ(snap1.snapshotGamePackets[1].packetId, protocol::PacketIds::PlayerList);
    EXPECT_EQ(snap1.snapshotGamePackets[1].payload, otherPlOrig);
    EXPECT_EQ(snap1.snapshotGamePackets[2].packetId, protocol::PacketIds::PlayerSkin);
    EXPECT_EQ(snap1.snapshotGamePackets[2].payload, buildPlayerSkinPayload(kTargetG, false, "skin_tail"));
    EXPECT_EQ(snap1.snapshotGamePackets[3].packetId, protocol::PacketIds::PlayerSkin);
    EXPECT_EQ(snap1.snapshotGamePackets[3].payload, otherSkinOrig);

    // Collecting again produces identical output, proving cached packets remain un-remapped.
    PassiveWorldSnapshot const snap2 = cache.collectSnapshot({}, {}, {}, native);
    ASSERT_EQ(snap2.snapshotGamePackets.size(), 4u);
    for (std::size_t i = 0; i < snap1.snapshotGamePackets.size(); ++i) {
        EXPECT_EQ(snap2.snapshotGamePackets[i].packetId, snap1.snapshotGamePackets[i].packetId);
        EXPECT_EQ(snap2.snapshotGamePackets[i].payload, snap1.snapshotGamePackets[i].payload);
    }
}

TEST(LocalPlayerRemapIntegrationTest, SetPlayerSkinTrustedRoundTrip) {

    std::string const untrusted = buildPlayerSkinPayload(kLocalUuid, false, "skin_tail");
    auto const        trusted   = protocol::setPlayerSkinTrusted(untrusted, true);
    ASSERT_EQ(trusted.status, protocol::PacketTransformStatus::Changed);
    ASSERT_TRUE(trusted.changed());
    EXPECT_EQ(trusted.payload, buildPlayerSkinPayload(kLocalUuid, true, "skin_tail"));

    auto const unchanged = protocol::setPlayerSkinTrusted(trusted.payload, true);
    EXPECT_EQ(unchanged.status, protocol::PacketTransformStatus::Unchanged);
    EXPECT_TRUE(unchanged.unchanged());
}

TEST(LocalPlayerRemapIntegrationTest, RejectsCorruptedSensitivePacketsInCodecAndSnapshot) {
    game::fake::ScopedFakeContext ctx;
    auto const native = game::fake::nativeRemap(ctx);

    std::string const badList("\x01\x01\x00\x10\x11\x12\x13", 7);
    std::string const badAddPlayer = protocol::encodeMinimalAddPlayer({}).substr(0, 12);
    ByteBuffer        emoteBuf;
    emoteBuf.writeUnsignedVarInt64(7);
    std::string const badEmote = std::move(emoteBuf.mBuffer);
    std::string const badSkin(8, '\x10');

    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::PlayerList, badList, kSpec, {}, native).status,
        protocol::LocalPlayerRemapStatus::Failed
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::AddPlayer, badAddPlayer, kSpec, {}, native).status,
        protocol::LocalPlayerRemapStatus::Failed
    );
    EXPECT_EQ(protocol::remapLocalPlayerPacket(P::Emote, badEmote, kSpec).status, protocol::LocalPlayerRemapStatus::Failed);
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::PlayerSkin, badSkin, kSpec, {}, native).status,
        protocol::LocalPlayerRemapStatus::Failed
    );

    auto const validList = buildPlayerListAddPayload(kLocalUuid, 42, "Local", "");

    PassiveWorldCache cache;
    cache.observePacket(P::StartGame, buildStartGamePayload(42, 7));
    cache.observePacket(P::PlayerList, validList);
    cache.observePacket(P::PlayerList, badList);
    cache.observePacket(P::PlayerSkin, badSkin);
    PassiveWorldSnapshot const snap = cache.collectSnapshot({}, {}, {}, native);
    EXPECT_EQ(snap.droppedFailedSnapshotPackets, 2u);
    ASSERT_EQ(snap.snapshotGamePackets.size(), 1u);
    EXPECT_EQ(snap.snapshotGamePackets[0].packetId, P::PlayerList);
    EXPECT_EQ(snap.snapshotGamePackets[0].payload, buildPlayerListAddPayload(kTargetG, kTargetU, "Local", ""));
}

TEST(LocalPlayerRemapIntegrationTest, SetPlayerListSkinsTrustedRoundTrip) {

    std::string const untrusted = buildPlayerListAddPayload(kLocalUuid, 42, "Local", std::string_view("\x00", 1));
    auto const        trusted   = protocol::setPlayerListSkinsTrusted(untrusted, true);
    ASSERT_EQ(trusted.status, protocol::PacketTransformStatus::Changed);
    ASSERT_TRUE(trusted.changed());
    EXPECT_EQ(trusted.payload, buildPlayerListAddPayload(kLocalUuid, 42, "Local", std::string_view("\x01", 1)));

    EXPECT_EQ(protocol::setPlayerListSkinsTrusted(trusted.payload, true).status, protocol::PacketTransformStatus::Unchanged);

    auto const reverted = protocol::setPlayerListSkinsTrusted(trusted.payload, false);
    ASSERT_EQ(reverted.status, protocol::PacketTransformStatus::Changed);
    EXPECT_EQ(reverted.payload, untrusted);
    EXPECT_EQ(protocol::setPlayerListSkinsTrusted(reverted.payload, false).status, protocol::PacketTransformStatus::Unchanged);
}

TEST(LocalPlayerRemapParityTest, StartGameAndUpdateTradeRemapAndStatusClassification) {

    // StartGame remaps uniqueId and runtimeId independently or together.
    game::fake::ScopedFakeContext ctx;
    auto const native = game::fake::nativeRemap(ctx);
    auto checkStart = [&](int64_t uid, uint64_t rid, int64_t targetUid, uint64_t targetRid) {
        auto result = protocol::remapLocalPlayerPacket(P::StartGame, buildStartGamePayload(uid, rid), kSpec, {}, native);
        ASSERT_TRUE(result.remapped());
        EXPECT_EQ(result.payload, buildStartGamePayload(targetUid, targetRid));
    };
    checkStart(42, 7, kTargetU, kTargetR);
    checkStart(42, 99, kTargetU, 99);
    checkStart(99, 7, 99, kTargetR);
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::StartGame, buildStartGamePayload(99, 88), kSpec, {}, native).status,
        protocol::LocalPlayerRemapStatus::NotMatched
    );

    // UpdateTrade remaps entityUniqueId and lastTradingPlayer independently.
    expectRemap(P::UpdateTrade, trade(42, 99), trade(kTargetU, 99));
    expectRemap(P::UpdateTrade, trade(99, 42), trade(99, kTargetU));
    expectRemap(P::UpdateTrade, trade(42, 42), trade(kTargetU, kTargetU));
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::UpdateTrade, trade(99, 88), kSpec).status,
        protocol::LocalPlayerRemapStatus::NotMatched
    );

    // Status classification: NotApplicable, SourceUnresolved, Unsupported.
    protocol::LocalPlayerRemapSpec const uuidOnly{.sourceUuid = kLocalUuid, .targetUuid = kTargetG};
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::StartGame, buildStartGamePayload(42, 7), uuidOnly).status,
        protocol::LocalPlayerRemapStatus::SourceUnresolved
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::UpdateTrade, trade(42, 99), uuidOnly).status,
        protocol::LocalPlayerRemapStatus::SourceUnresolved
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::StartGame, buildStartGamePayload(42, 7), kSpec, 6u, native).status,
        protocol::LocalPlayerRemapStatus::Unsupported
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::UpdateTrade, trade(42, 99), kSpec, 99u).status,
        protocol::LocalPlayerRemapStatus::Unsupported
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::SetTime, "x", kSpec).status,
        protocol::LocalPlayerRemapStatus::NotApplicable
    );
}

TEST(LocalPlayerRemapParityTest, PlayerListUnknownActionFailsAndRemoveWithoutUuidIsSourceUnresolved) {
    game::fake::ScopedFakeContext ctx;
    auto const native = game::fake::nativeRemap(ctx);

    // Unknown action/variant tag fails remap, fails skin trust with Invalid, and preserves caller out on parse.
    ByteBuffer unknownCereal;
    unknownCereal.writeUnsignedVarInt(1u);
    unknownCereal.writeByte(2u);
    unknownCereal.writeByte(2u);
    unknownCereal.write(kLocalUuid.data(), kLocalUuid.size());

    ByteBuffer unknownFlat;
    unknownFlat.writeByte(2u);
    unknownFlat.writeUnsignedVarInt(1u);
    unknownFlat.write(kLocalUuid.data(), kLocalUuid.size());

    for (std::string_view const badPayload : {unknownCereal.view(), unknownFlat.view()}) {
        EXPECT_EQ(
            protocol::remapLocalPlayerPacket(P::PlayerList, badPayload, kSpec, {}, native).status,
            protocol::LocalPlayerRemapStatus::Failed
        );
        EXPECT_EQ(protocol::setPlayerListSkinsTrusted(badPayload, true).status, protocol::PacketTransformStatus::Invalid);

        std::vector<protocol::PlayerListEntrySummary> out{
            protocol::PlayerListEntrySummary{.uuid = kOtherUuid, .uniqueId = 777, .name = "Keep", .isRemove = false}
        };
        EXPECT_FALSE(protocol::parsePlayerListEntries(badPayload, out));
        ASSERT_EQ(out.size(), 1u);
        EXPECT_EQ(out[0].uniqueId, 777);
        EXPECT_EQ(out[0].name, "Keep");
    }

    // Remove entry without sourceUuid reports SourceUnresolved.
    protocol::LocalPlayerRemapSpec const uniqueOnly{.sourceUniqueId = int64_t{42}, .targetUniqueId = kTargetU};
    ByteBuffer                        cerealRemove;
    cerealRemove.writeUnsignedVarInt(1u);
    cerealRemove.writeByte(0u);
    cerealRemove.writeByte(1u);
    cerealRemove.write(kLocalUuid.data(), kLocalUuid.size());
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::PlayerList, cerealRemove.view(), uniqueOnly, {}, native).status,
        protocol::LocalPlayerRemapStatus::SourceUnresolved
    );

    ByteBuffer flatRemove;
    flatRemove.writeByte(1u);
    flatRemove.writeUnsignedVarInt(1u);
    flatRemove.write(kLocalUuid.data(), kLocalUuid.size());
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::PlayerList, flatRemove.view(), uniqueOnly, {}, native).status,
        protocol::LocalPlayerRemapStatus::SourceUnresolved
    );
}

} // namespace
} // namespace playback::core::recording
