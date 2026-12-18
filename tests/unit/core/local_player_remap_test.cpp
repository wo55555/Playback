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
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::recording {
namespace {

using core::format::ByteBuffer;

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

[[nodiscard]] std::string buildUniqueIdPayload(int64_t uniqueId, std::string_view tail) {
    ByteBuffer buf;
    buf.writeVarInt64(uniqueId);
    if (!tail.empty()) {
        buf.write(tail.data(), tail.size());
    }
    return std::move(buf.mBuffer);
}

[[nodiscard]] std::string buildRuntimeIdPayload(uint64_t runtimeId, std::string_view tail) {
    ByteBuffer buf;
    buf.writeUnsignedVarInt64(runtimeId);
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

void writePrivacy(ByteBuffer& buf, bool scrubbed) {
    buf.writeString(scrubbed ? "" : "xuid");
    buf.writeString(scrubbed ? "" : "platform");
}

std::string addPlayer(int64_t uid, uint64_t rid, Uuid const& uuid, int64_t link, bool scrubbed) {
    ByteBuffer buf;
    buf.writeVarInt64(uid);
    buf.writeUnsignedVarInt64(rid);
    buf.write(uuid.data(), uuid.size());
    buf.writeUnsignedVarInt(1);
    buf.writeVarInt64(99);
    buf.writeVarInt64(link);
    writePrivacy(buf, scrubbed);
    return std::move(buf.mBuffer);
}

std::string mixedList(int64_t uid, Uuid const& uuid, bool scrubbed) {
    ByteBuffer buf;
    buf.writeUnsignedVarInt(4);
    auto add = [&](Uuid const& id, int64_t unique, std::string_view name, bool clear) {
        buf.writeByte(1);
        buf.writeByte(0);
        buf.write(id.data(), id.size());
        buf.writeVarInt64(unique);
        buf.writeString(name);
        writePrivacy(buf, clear);
    };
    add(kOtherUuid, 99, "Other", false);
    add(uuid, uid, "Local", scrubbed);
    for (auto const& id : {uuid, kOtherUuid}) {
        buf.writeByte(0);
        buf.writeByte(1);
        buf.write(id.data(), id.size());
    }
    return std::move(buf.mBuffer);
}

std::string fixture(uint16_t id, bool mapped) {
    auto const  uid  = mapped ? kTargetU : int64_t{42};
    auto const  rid  = mapped ? kTargetR : uint64_t{7};
    auto const& uuid = mapped ? kTargetG : kLocalUuid;
    ByteBuffer  buf;
    switch (id) {
    case P::StartGame:
        return buildStartGamePayload(uid, rid);
    case P::AddPlayer:
        return addPlayer(uid, rid, uuid, uid, mapped);
    case P::PlayerList:
        return mixedList(uid, uuid, mapped);
    case P::UpdateTrade:
        buf.writeByte(3u);
        buf.writeByte(15u);
        buf.writeVarInt(-1);
        buf.writeVarInt(2);
        buf.writeVarInt64(99);
        buf.writeVarInt64(uid);
        break;
    case P::PlayerSkin:
        return buildPlayerSkinPayload(uuid, false, "skin");
    case P::AddActor:
        buf.writeUnsignedVarInt(2);
        buf.writeVarInt64(uid);
        buf.writeVarInt64(99);
        buf.writeVarInt64(99);
        buf.writeVarInt64(uid);
        break;
    case P::SetActorLink:
        buf.writeVarInt64(uid);
        buf.writeVarInt64(uid);
        break;
    case P::SetScore:
        buf.writeUnsignedVarInt(4);
        buf.writeByte(1);
        buf.writeVarInt64(uid);
        buf.writeByte(3);
        buf.writeString("42");
        buf.writeByte(2);
        buf.writeVarInt64(uid);
        buf.writeByte(1);
        buf.writeVarInt64(99);
        break;
    case P::SetScoreboardIdentity:
        buf.writeByte(0);
        buf.writeUnsignedVarInt(2);
        buf.writeVarInt64(42);
        buf.writeVarInt64(99);
        buf.writeVarInt64(11);
        buf.writeVarInt64(uid);
        break;
    case P::Emote:
        buf.writeUnsignedVarInt64(rid);
        writePrivacy(buf, mapped);
        break;
    case P::TakeItemActor:
        buf.writeUnsignedVarInt64(88);
        buf.writeUnsignedVarInt64(rid);
        break;
    case P::TriggerAnimation:
        buf.writeUnsignedVarInt(4);
        buf.writeUnsignedVarInt64(88);
        buf.writeUnsignedVarInt64(rid);
        buf.writeUnsignedVarInt64(66);
        buf.writeUnsignedVarInt64(rid);
        break;
    default:
        return findLocalPlayerRemapDescriptor(id)->kind == LocalPlayerRemapKind::UniqueId
                 ? buildUniqueIdPayload(uid, "tail")
                 : buildRuntimeIdPayload(rid, "tail");
    }
    buf.writeString("tail");
    return std::move(buf.mBuffer);
}

void expectRemap(uint16_t id, std::string const& input, std::string const& expected) {
    auto const result = protocol::remapLocalPlayerPacket(id, input, kSpec);
    ASSERT_EQ(result.status, protocol::LocalPlayerRemapStatus::Remapped);
    EXPECT_EQ(result.payload, expected);
}

TEST(LocalPlayerRemapParityTest, EveryPacketMatchesOrReturnsNullWithoutReencoding) {
    auto                  miss  = kSpec;
    miss.sourceUniqueId         = 1234;
    miss.sourceRuntimeId        = 5678;
    miss.sourceUuid             = Uuid{};
    for (auto const& entry : kLocalPlayerRemapPackets) {
        auto const id    = entry.packetId;
        auto const input = fixture(id, false);
        expectRemap(id, input, fixture(id, true));
        EXPECT_EQ(protocol::remapLocalPlayerPacket(id, input, miss).status, protocol::LocalPlayerRemapStatus::NotMatched);
        EXPECT_EQ(protocol::remapLocalPlayerPacket(id, input, {}).status, protocol::LocalPlayerRemapStatus::SourceUnresolved);
        EXPECT_EQ(
            protocol::remapLocalPlayerPacket(id, input, kSpec, 1u).status,
            protocol::LocalPlayerRemapStatus::Unsupported
        );
    }
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::SetTime, "payload", kSpec).status,
        protocol::LocalPlayerRemapStatus::NotApplicable
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::MovePlayer, "payload", kSpec).status,
        protocol::LocalPlayerRemapStatus::NotApplicable
    );
}

TEST(LocalPlayerRemapParityTest, AddPlayerCouplesAnyBodyMatchButIsolatesLinks) {
    auto const            expected = addPlayer(kTargetU, kTargetR, kTargetG, 99, true);
    expectRemap(P::AddPlayer, addPlayer(42, 88, kOtherUuid, 99, false), expected);
    expectRemap(P::AddPlayer, addPlayer(99, 7, kOtherUuid, 99, false), expected);
    expectRemap(P::AddPlayer, addPlayer(99, 88, kLocalUuid, 99, false), expected);
    expectRemap(P::AddPlayer, addPlayer(99, 88, kOtherUuid, 42, false), addPlayer(99, 88, kOtherUuid, kTargetU, false));
}

TEST(LocalPlayerRemapParityTest, PlayerListPreservesOtherEntriesAndScrubsOnlyLocalAdd) {
    expectRemap(P::PlayerList, mixedList(99, kLocalUuid, false), mixedList(kTargetU, kTargetG, true));
}

TEST(LocalPlayerRemapParityTest, ScoresRemapPlayerAndEntityButPreserveFakeAndRemove) {
    for (auto id : {P::SetScore, P::SetScoreboardIdentity}) expectRemap(id, fixture(id, false), fixture(id, true));
    ByteBuffer remove;
    remove.writeByte(1);
    remove.writeUnsignedVarInt(1);
    remove.writeVarInt64(42);
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::SetScoreboardIdentity, remove.view(), kSpec).status,
        protocol::LocalPlayerRemapStatus::NotMatched
    );
}

TEST(LocalPlayerRemapParityTest, LinksRemapBothEndpointsIndependently) {
    expectRemap(P::AddActor, fixture(P::AddActor, false), fixture(P::AddActor, true));
    auto const other    = buildUniqueIdPayload(99, "");
    auto const local    = buildUniqueIdPayload(42, "");
    auto const recorded = buildUniqueIdPayload(kTargetU, "");
    expectRemap(P::SetActorLink, local + other, recorded + other);
    expectRemap(P::SetActorLink, other + local, other + recorded);
}

TEST(LocalPlayerRemapParityTest, RuntimeListsItemsAndEmotePrivacy) {
    for (auto id : {P::Emote, P::TakeItemActor, P::TriggerAnimation})
        expectRemap(id, fixture(id, false), fixture(id, true));
    auto const actor = buildRuntimeIdPayload(88, "");
    expectRemap(P::TakeItemActor, buildRuntimeIdPayload(7, actor), buildRuntimeIdPayload(kTargetR, actor));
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
    auto const unresolved = cache.collectSnapshot();
    EXPECT_TRUE(unresolved.snapshotGamePackets.empty());
    EXPECT_EQ(unresolved.droppedUnresolvedSnapshotPackets, 4u);
    cache.observePacket(protocol::PacketIds::StartGame, sgPayload);

    auto const localPl   = protocol::remapLocalPlayerPacket(P::PlayerList, localPlOrig, kSpec);
    auto const localSkin = protocol::remapLocalPlayerPacket(P::PlayerSkin, localSkinOrig, kSpec);
    ASSERT_EQ(localPl.status, protocol::LocalPlayerRemapStatus::Remapped);
    ASSERT_EQ(localSkin.status, protocol::LocalPlayerRemapStatus::Remapped);

    PassiveWorldSnapshot const snap1 = cache.collectSnapshot();
    EXPECT_EQ(snap1.droppedUnresolvedSnapshotPackets, 0u);
    ASSERT_EQ(snap1.snapshotGamePackets.size(), 4u);
    EXPECT_EQ(snap1.snapshotGamePackets[0].packetId, protocol::PacketIds::PlayerList);
    EXPECT_EQ(snap1.snapshotGamePackets[0].payload, localPl.payload);
    EXPECT_EQ(snap1.snapshotGamePackets[1].packetId, protocol::PacketIds::PlayerList);
    EXPECT_EQ(snap1.snapshotGamePackets[1].payload, otherPlOrig);
    EXPECT_EQ(snap1.snapshotGamePackets[2].packetId, protocol::PacketIds::PlayerSkin);
    EXPECT_EQ(snap1.snapshotGamePackets[2].payload, localSkin.payload);
    EXPECT_EQ(snap1.snapshotGamePackets[3].packetId, protocol::PacketIds::PlayerSkin);
    EXPECT_EQ(snap1.snapshotGamePackets[3].payload, otherSkinOrig);

    // Collecting again produces identical output, proving cached packets remain un-remapped.
    PassiveWorldSnapshot const snap2 = cache.collectSnapshot();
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

    std::string const badList("\x01\x01\x00\x10\x11\x12\x13", 7);
    ByteBuffer        addBuf;
    addBuf.writeVarInt64(42);
    addBuf.writeUnsignedVarInt64(7);
    addBuf.write("\x10\x11\x12\x13", 4);
    std::string const badAddPlayer = std::move(addBuf.mBuffer);
    ByteBuffer        emoteBuf;
    emoteBuf.writeUnsignedVarInt64(7);
    std::string const badEmote = std::move(emoteBuf.mBuffer);
    std::string const badSkin(8, '\x10');

    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::PlayerList, badList, kSpec).status,
        protocol::LocalPlayerRemapStatus::Failed
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::AddPlayer, badAddPlayer, kSpec).status,
        protocol::LocalPlayerRemapStatus::Failed
    );
    EXPECT_EQ(protocol::remapLocalPlayerPacket(P::Emote, badEmote, kSpec).status, protocol::LocalPlayerRemapStatus::Failed);
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::PlayerSkin, badSkin, kSpec).status,
        protocol::LocalPlayerRemapStatus::Failed
    );

    auto const validList = buildPlayerListAddPayload(kLocalUuid, 42, "Local", "");
    auto const mapped    = protocol::remapLocalPlayerPacket(P::PlayerList, validList, kSpec);
    ASSERT_EQ(mapped.status, protocol::LocalPlayerRemapStatus::Remapped);

    PassiveWorldCache cache;
    cache.observePacket(P::StartGame, buildStartGamePayload(42, 7));
    cache.observePacket(P::PlayerList, validList);
    cache.observePacket(P::PlayerList, badList);
    cache.observePacket(P::PlayerSkin, badSkin);
    PassiveWorldSnapshot const snap = cache.collectSnapshot();
    ASSERT_EQ(snap.snapshotGamePackets.size(), 1u);
    EXPECT_EQ(snap.snapshotGamePackets[0].packetId, P::PlayerList);
    EXPECT_EQ(snap.snapshotGamePackets[0].payload, mapped.payload);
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
    expectRemap(P::StartGame, buildStartGamePayload(42, 7), buildStartGamePayload(kTargetU, kTargetR));
    expectRemap(P::StartGame, buildStartGamePayload(42, 99), buildStartGamePayload(kTargetU, 99));
    expectRemap(P::StartGame, buildStartGamePayload(99, 7), buildStartGamePayload(99, kTargetR));
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::StartGame, buildStartGamePayload(99, 88), kSpec).status,
        protocol::LocalPlayerRemapStatus::NotMatched
    );

    // UpdateTrade remaps entityUniqueId and lastTradingPlayer independently.
    auto makeTrade = [](int64_t entityId, int64_t lastPlayer) {
        ByteBuffer buf;
        buf.writeByte(3u);
        buf.writeByte(15u);
        buf.writeVarInt(-1);
        buf.writeVarInt(2);
        buf.writeVarInt64(entityId);
        buf.writeVarInt64(lastPlayer);
        buf.writeString("nbt_tail");
        return std::move(buf.mBuffer);
    };
    expectRemap(P::UpdateTrade, makeTrade(42, 99), makeTrade(kTargetU, 99));
    expectRemap(P::UpdateTrade, makeTrade(99, 42), makeTrade(99, kTargetU));
    expectRemap(P::UpdateTrade, makeTrade(42, 42), makeTrade(kTargetU, kTargetU));
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::UpdateTrade, makeTrade(99, 88), kSpec).status,
        protocol::LocalPlayerRemapStatus::NotMatched
    );

    // Status classification: NotApplicable, SourceUnresolved, Unsupported.
    protocol::LocalPlayerRemapSpec const uuidOnly{.sourceUuid = kLocalUuid, .targetUuid = kTargetG};
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::StartGame, buildStartGamePayload(42, 7), uuidOnly).status,
        protocol::LocalPlayerRemapStatus::SourceUnresolved
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::UpdateTrade, makeTrade(42, 99), uuidOnly).status,
        protocol::LocalPlayerRemapStatus::SourceUnresolved
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::StartGame, buildStartGamePayload(42, 7), kSpec, 1u).status,
        protocol::LocalPlayerRemapStatus::Unsupported
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::UpdateTrade, makeTrade(42, 99), kSpec, 1u).status,
        protocol::LocalPlayerRemapStatus::Unsupported
    );
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::SetTime, "x", kSpec).status,
        protocol::LocalPlayerRemapStatus::NotApplicable
    );
}

TEST(LocalPlayerRemapParityTest, PlayerListUnknownActionFailsAndRemoveWithoutUuidIsSourceUnresolved) {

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
            protocol::remapLocalPlayerPacket(P::PlayerList, badPayload, kSpec).status,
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
        protocol::remapLocalPlayerPacket(P::PlayerList, cerealRemove.view(), uniqueOnly).status,
        protocol::LocalPlayerRemapStatus::SourceUnresolved
    );

    ByteBuffer flatRemove;
    flatRemove.writeByte(1u);
    flatRemove.writeUnsignedVarInt(1u);
    flatRemove.write(kLocalUuid.data(), kLocalUuid.size());
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(P::PlayerList, flatRemove.view(), uniqueOnly).status,
        protocol::LocalPlayerRemapStatus::SourceUnresolved
    );
}

} // namespace
} // namespace playback::core::recording
