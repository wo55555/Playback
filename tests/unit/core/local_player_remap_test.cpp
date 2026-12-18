#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/LocalPlayerRemap.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/ports/PacketCodec.h"
#include "testing/fake_packet_codec.h"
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

class ScopedFakePacketCodec {
public:
    ScopedFakePacketCodec() : mPrevious(ports::tryPacketCodec()) { ports::setPacketCodec(&mCodec); }
    ~ScopedFakePacketCodec() { ports::setPacketCodec(mPrevious); }

    ScopedFakePacketCodec(ScopedFakePacketCodec const&)            = delete;
    ScopedFakePacketCodec& operator=(ScopedFakePacketCodec const&) = delete;

private:
    testing::FakePacketCodec mCodec;
    ports::IPacketCodec*     mPrevious{nullptr};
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
constexpr ports::LocalPlayerRemapSpec kSpec{42, 7, kLocalUuid, kTargetU, kTargetR, kTargetG};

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
    auto const result = ports::packetCodec().remapLocalPlayerPacket(id, input, kSpec);
    ASSERT_EQ(result.status, ports::LocalPlayerRemapStatus::Remapped);
    EXPECT_EQ(result.payload, expected);
}

TEST(LocalPlayerRemapParityTest, EveryPacketMatchesOrReturnsNullWithoutReencoding) {
    ScopedFakePacketCodec scopedCodec;
    auto const&           codec = ports::packetCodec();
    auto                  miss  = kSpec;
    miss.sourceUniqueId         = 1234;
    miss.sourceRuntimeId        = 5678;
    miss.sourceUuid             = Uuid{};
    for (auto const& entry : kLocalPlayerRemapPackets) {
        auto const id    = entry.packetId;
        auto const input = fixture(id, false);
        expectRemap(id, input, fixture(id, true));
        EXPECT_EQ(codec.remapLocalPlayerPacket(id, input, miss).status, ports::LocalPlayerRemapStatus::NotMatched);
        EXPECT_EQ(codec.remapLocalPlayerPacket(id, input, {}).status, ports::LocalPlayerRemapStatus::SourceUnresolved);
        EXPECT_EQ(
            codec.remapLocalPlayerPacket(id, input, kSpec, 1u).status,
            ports::LocalPlayerRemapStatus::Unsupported
        );
    }
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::SetTime, "payload", kSpec).status,
        ports::LocalPlayerRemapStatus::NotApplicable
    );
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::MovePlayer, "payload", kSpec).status,
        ports::LocalPlayerRemapStatus::NotApplicable
    );
}

TEST(LocalPlayerRemapParityTest, AddPlayerCouplesAnyBodyMatchButIsolatesLinks) {
    ScopedFakePacketCodec scopedCodec;
    auto const            expected = addPlayer(kTargetU, kTargetR, kTargetG, 99, true);
    expectRemap(P::AddPlayer, addPlayer(42, 88, kOtherUuid, 99, false), expected);
    expectRemap(P::AddPlayer, addPlayer(99, 7, kOtherUuid, 99, false), expected);
    expectRemap(P::AddPlayer, addPlayer(99, 88, kLocalUuid, 99, false), expected);
    expectRemap(P::AddPlayer, addPlayer(99, 88, kOtherUuid, 42, false), addPlayer(99, 88, kOtherUuid, kTargetU, false));
}

TEST(LocalPlayerRemapParityTest, PlayerListPreservesOtherEntriesAndScrubsOnlyLocalAdd) {
    ScopedFakePacketCodec scopedCodec;
    expectRemap(P::PlayerList, mixedList(99, kLocalUuid, false), mixedList(kTargetU, kTargetG, true));
}

TEST(LocalPlayerRemapParityTest, ScoresRemapPlayerAndEntityButPreserveFakeAndRemove) {
    ScopedFakePacketCodec scopedCodec;
    for (auto id : {P::SetScore, P::SetScoreboardIdentity}) expectRemap(id, fixture(id, false), fixture(id, true));
    ByteBuffer remove;
    remove.writeByte(1);
    remove.writeUnsignedVarInt(1);
    remove.writeVarInt64(42);
    EXPECT_EQ(
        ports::packetCodec().remapLocalPlayerPacket(P::SetScoreboardIdentity, remove.view(), kSpec).status,
        ports::LocalPlayerRemapStatus::NotMatched
    );
}

TEST(LocalPlayerRemapParityTest, LinksRemapBothEndpointsIndependently) {
    ScopedFakePacketCodec scopedCodec;
    expectRemap(P::AddActor, fixture(P::AddActor, false), fixture(P::AddActor, true));
    auto const other    = buildUniqueIdPayload(99, "");
    auto const local    = buildUniqueIdPayload(42, "");
    auto const recorded = buildUniqueIdPayload(kTargetU, "");
    expectRemap(P::SetActorLink, local + other, recorded + other);
    expectRemap(P::SetActorLink, other + local, other + recorded);
}

TEST(LocalPlayerRemapParityTest, RuntimeListsItemsAndEmotePrivacy) {
    ScopedFakePacketCodec scopedCodec;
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
    ports::LocalPlayerRemapSpec const emptySpec{};
    for (auto const& entry : kLocalPlayerRemapPackets) {
        EXPECT_FALSE(canRemapLocalPlayerPacket(entry.packetId, emptySpec));
    }
    EXPECT_FALSE(canRemapLocalPlayerPacket(protocol::PacketIds::StartGame, emptySpec));

    ports::LocalPlayerRemapSpec uniqueOnly;
    uniqueOnly.sourceUniqueId = int64_t{42};
    for (auto const& entry : kLocalPlayerRemapPackets) {
        EXPECT_EQ(canRemapLocalPlayerPacket(entry.packetId, uniqueOnly), (entry.identityMask & kIdentityUniqueId) != 0);
    }

    ports::LocalPlayerRemapSpec runtimeOnly;
    runtimeOnly.sourceRuntimeId = uint64_t{7};
    for (auto const& entry : kLocalPlayerRemapPackets) {
        EXPECT_EQ(
            canRemapLocalPlayerPacket(entry.packetId, runtimeOnly),
            (entry.identityMask & kIdentityRuntimeId) != 0
        );
    }

    ports::LocalPlayerRemapSpec uuidOnly;
    uuidOnly.sourceUuid = kLocalUuid;
    for (auto const& entry : kLocalPlayerRemapPackets) {
        EXPECT_EQ(canRemapLocalPlayerPacket(entry.packetId, uuidOnly), (entry.identityMask & kIdentityUuid) != 0);
    }

    ports::LocalPlayerRemapSpec fullSpec;
    fullSpec.sourceUniqueId  = int64_t{42};
    fullSpec.sourceRuntimeId = uint64_t{7};
    fullSpec.sourceUuid      = kLocalUuid;
    for (auto const& entry : kLocalPlayerRemapPackets) {
        EXPECT_TRUE(canRemapLocalPlayerPacket(entry.packetId, fullSpec));
        EXPECT_EQ(
            classifyLocalPlayerRemapPrecondition(entry.packetId, emptySpec),
            ports::LocalPlayerRemapStatus::SourceUnresolved
        );
        EXPECT_EQ(
            classifyLocalPlayerRemapPrecondition(entry.packetId, fullSpec),
            ports::LocalPlayerRemapStatus::NotMatched
        );
    }
    EXPECT_TRUE(canRemapLocalPlayerPacket(protocol::PacketIds::StartGame, fullSpec));
    EXPECT_TRUE(canRemapLocalPlayerPacket(protocol::PacketIds::UpdateTrade, fullSpec));
    EXPECT_FALSE(canRemapLocalPlayerPacket(protocol::PacketIds::MovePlayer, fullSpec));
    EXPECT_EQ(
        classifyLocalPlayerRemapPrecondition(protocol::PacketIds::MovePlayer, fullSpec),
        ports::LocalPlayerRemapStatus::NotApplicable
    );
}

TEST(LocalPlayerRemapHelpersTest, RemapIdentityHelpersAndPrivacyScrubbing) {
    ports::LocalPlayerRemapSpec const emptySpec{};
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

    ports::LocalPlayerRemapSpec spec;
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
    ScopedFakePacketCodec scopedCodec;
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

    auto const localPl   = ports::packetCodec().remapLocalPlayerPacket(P::PlayerList, localPlOrig, kSpec);
    auto const localSkin = ports::packetCodec().remapLocalPlayerPacket(P::PlayerSkin, localSkinOrig, kSpec);
    ASSERT_EQ(localPl.status, ports::LocalPlayerRemapStatus::Remapped);
    ASSERT_EQ(localSkin.status, ports::LocalPlayerRemapStatus::Remapped);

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
    ScopedFakePacketCodec scopedCodec;
    auto const&           codec = ports::packetCodec();

    std::string const untrusted = buildPlayerSkinPayload(kLocalUuid, false, "skin_tail");
    auto const        trusted   = codec.setPlayerSkinTrusted(untrusted, true);
    ASSERT_EQ(trusted.status, ports::PacketTransformStatus::Changed);
    ASSERT_TRUE(trusted.changed());
    EXPECT_EQ(trusted.payload, buildPlayerSkinPayload(kLocalUuid, true, "skin_tail"));

    auto const unchanged = codec.setPlayerSkinTrusted(trusted.payload, true);
    EXPECT_EQ(unchanged.status, ports::PacketTransformStatus::Unchanged);
    EXPECT_TRUE(unchanged.unchanged());
}

class PlayerListSkinTrustCodec final : public ports::IPacketCodec {
public:
    [[nodiscard]] std::optional<ports::StartGameIdentity>
    parseStartGameIdentity(std::string_view payload) const noexcept override {
        return mInner.parseStartGameIdentity(payload);
    }
    [[nodiscard]] bool parseStartGameEnvironment(
        std::string_view                   payload,
        ports::StartGameEnvironmentValues& out
    ) const noexcept override {
        return mInner.parseStartGameEnvironment(payload, out);
    }
    [[nodiscard]] std::optional<ports::AddPlayerHeader>
    parseAddPlayerHeader(std::string_view payload) const noexcept override {
        return mInner.parseAddPlayerHeader(payload);
    }
    [[nodiscard]] std::string encodeMinimalAddPlayer(ports::MinimalAddPlayerSpec const& spec) const override {
        return mInner.encodeMinimalAddPlayer(spec);
    }
    [[nodiscard]] bool parsePlayerListEntries(
        std::string_view                            payload,
        std::vector<ports::PlayerListEntrySummary>& out
    ) const noexcept override {
        return mInner.parsePlayerListEntries(payload, out);
    }
    [[nodiscard]] ports::LocalPlayerRemapResult remapLocalPlayerPacket(
        uint16_t                           packetId,
        std::string_view                   payload,
        ports::LocalPlayerRemapSpec const& spec,
        std::optional<uint32_t>            serializationMode = std::nullopt
    ) const override {
        return mInner.remapLocalPlayerPacket(packetId, payload, spec, serializationMode);
    }
    [[nodiscard]] ports::PacketTransformResult setPlayerSkinTrusted(
        std::string_view        payload,
        bool                    trusted,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) const override {
        return mInner.setPlayerSkinTrusted(payload, trusted, serializationMode);
    }
    [[nodiscard]] ports::PacketTransformResult setPlayerListSkinsTrusted(
        std::string_view        payload,
        bool                    trusted,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) const override {
        if (serializationMode.has_value() && *serializationMode != 0u) {
            return {ports::PacketTransformStatus::Unsupported, {}};
        }
        if (payload.empty()) return {ports::PacketTransformStatus::Invalid, {}};
        char const desired = trusted ? '\x01' : '\x00';
        if (payload.back() == desired) return {ports::PacketTransformStatus::Unchanged, {}};
        if (payload.back() != '\x00' && payload.back() != '\x01') {
            return {ports::PacketTransformStatus::Invalid, {}};
        }
        std::string out(payload);
        out.back() = desired;
        return {ports::PacketTransformStatus::Changed, std::move(out)};
    }
    [[nodiscard]] std::string encodeMovePlayer(ports::MovePlayerSpec const& spec) const override {
        return mInner.encodeMovePlayer(spec);
    }
    [[nodiscard]] std::string encodeMoveAbsoluteActor(ports::MoveAbsoluteActorSpec const& spec) const override {
        return mInner.encodeMoveAbsoluteActor(spec);
    }
    [[nodiscard]] std::optional<ports::LevelChunkHeader>
    parseLevelChunkHeader(std::string_view payload) const noexcept override {
        return mInner.parseLevelChunkHeader(payload);
    }
    [[nodiscard]] bool parseSubChunkPacket(std::string_view payload, ports::DecodedSubChunkPacket& out) const override {
        return mInner.parseSubChunkPacket(payload, out);
    }
    [[nodiscard]] std::string encodeSubChunkPacket(
        int32_t                                   dimension,
        int32_t                                   centerX,
        int32_t                                   centerY,
        int32_t                                   centerZ,
        std::span<ports::SubChunkEntryData const> entries
    ) const override {
        return mInner.encodeSubChunkPacket(dimension, centerX, centerY, centerZ, entries);
    }
    [[nodiscard]] bool
    parseSubChunkPacketEntries(std::string_view payload, std::vector<ports::SubChunkEntryData>& out) const override {
        return mInner.parseSubChunkPacketEntries(payload, out);
    }
    [[nodiscard]] std::optional<ports::DecodedSubChunkRequest>
    decodeSubChunkRequestPacket(std::string_view payload) const noexcept override {
        return mInner.decodeSubChunkRequestPacket(payload);
    }
    [[nodiscard]] std::string encodeSubChunkResponsePacket(
        int32_t                                                                                             dimension,
        int32_t                                                                                             centerX,
        int32_t                                                                                             centerY,
        int32_t                                                                                             centerZ,
        std::span<ports::SubChunkRequestOffset const>                                                       offsets,
        std::unordered_map<ports::SubChunkCoord, ports::SubChunkEntryData, ports::SubChunkCoordHash> const& index,
        std::size_t* outMatchedCount = nullptr,
        std::size_t* outAllAirCount  = nullptr
    ) const override {
        return mInner.encodeSubChunkResponsePacket(
            dimension,
            centerX,
            centerY,
            centerZ,
            offsets,
            index,
            outMatchedCount,
            outAllAirCount
        );
    }
    [[nodiscard]] ports::EncodedPersistentChunkPackets
    encodePersistentChunkPackets(core::format::PersistentChunkColumn const& col) const override {
        return mInner.encodePersistentChunkPackets(col);
    }
    [[nodiscard]] std::optional<int32_t>
    extractPacketDimension(uint16_t packetId, std::string_view payload) const noexcept override {
        return mInner.extractPacketDimension(packetId, payload);
    }
    [[nodiscard]] std::optional<ports::SetTimePacketView>
    parseSetTime(std::string_view payload) const noexcept override {
        return mInner.parseSetTime(payload);
    }
    [[nodiscard]] std::optional<ports::LevelEventPacketView>
    parseLevelEvent(std::string_view payload) const noexcept override {
        return mInner.parseLevelEvent(payload);
    }
    [[nodiscard]] std::optional<ports::GameRulesChangedPacketView>
    parseGameRulesChanged(std::string_view payload) const noexcept override {
        return mInner.parseGameRulesChanged(payload);
    }
    [[nodiscard]] std::string encodeGameRulesChanged(std::span<ports::GameRuleEntry const> rules) const override {
        return mInner.encodeGameRulesChanged(rules);
    }
    [[nodiscard]] std::optional<ports::AddActorHeader>
    parseAddActorHeader(std::string_view payload) const noexcept override {
        return mInner.parseAddActorHeader(payload);
    }
    [[nodiscard]] std::optional<ports::ActorSpawnIds>
    parseActorSpawnIds(std::string_view payload) const noexcept override {
        return mInner.parseActorSpawnIds(payload);
    }
    [[nodiscard]] std::optional<int64_t> parseRemoveActorUniqueId(std::string_view payload) const noexcept override {
        return mInner.parseRemoveActorUniqueId(payload);
    }
    [[nodiscard]] std::string encodeRemoveActor(int64_t uniqueId) const override {
        return mInner.encodeRemoveActor(uniqueId);
    }
    [[nodiscard]] std::optional<ports::SetDisplayObjectiveHeader>
    parseSetDisplayObjectiveHeader(std::string_view payload) const noexcept override {
        return mInner.parseSetDisplayObjectiveHeader(payload);
    }
    [[nodiscard]] std::optional<std::string>
    parseRemoveObjectiveName(std::string_view payload) const noexcept override {
        return mInner.parseRemoveObjectiveName(payload);
    }
    [[nodiscard]] std::string encodeRemoveObjective(std::string_view objectiveName) const override {
        return mInner.encodeRemoveObjective(objectiveName);
    }
    [[nodiscard]] std::optional<ports::ContainerOpenHeader>
    parseContainerOpenHeader(std::string_view payload) const noexcept override {
        return mInner.parseContainerOpenHeader(payload);
    }
    [[nodiscard]] std::optional<ports::ContainerCloseHeader>
    parseContainerCloseHeader(std::string_view payload) const noexcept override {
        return mInner.parseContainerCloseHeader(payload);
    }
    [[nodiscard]] std::string
    encodeContainerClose(int8_t containerId, int8_t containerType, bool serverInitiatedClose) const override {
        return mInner.encodeContainerClose(containerId, containerType, serverInitiatedClose);
    }
    [[nodiscard]] std::optional<ports::UpdateTradeHeader>
    parseUpdateTradeHeader(std::string_view payload) const noexcept override {
        return mInner.parseUpdateTradeHeader(payload);
    }
    [[nodiscard]] std::optional<ports::UpdateEquipHeader>
    parseUpdateEquipHeader(std::string_view payload) const noexcept override {
        return mInner.parseUpdateEquipHeader(payload);
    }
    [[nodiscard]] std::optional<ports::ChangeDimensionTarget>
    parseChangeDimension(std::string_view payload) const noexcept override {
        return mInner.parseChangeDimension(payload);
    }

private:
    testing::FakePacketCodec mInner;
};

struct ScopedPlayerListSkinTrustCodec {
    ScopedPlayerListSkinTrustCodec() : mPrevious(ports::tryPacketCodec()) { ports::setPacketCodec(&mCodec); }
    ~ScopedPlayerListSkinTrustCodec() { ports::setPacketCodec(mPrevious); }

    ScopedPlayerListSkinTrustCodec(ScopedPlayerListSkinTrustCodec const&)            = delete;
    ScopedPlayerListSkinTrustCodec& operator=(ScopedPlayerListSkinTrustCodec const&) = delete;

    PlayerListSkinTrustCodec mCodec;
    ports::IPacketCodec*     mPrevious{nullptr};
};

TEST(LocalPlayerRemapIntegrationTest, RejectsCorruptedSensitivePacketsInCodecAndSnapshot) {
    ScopedFakePacketCodec scopedCodec;
    auto const&           codec = ports::packetCodec();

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
        codec.remapLocalPlayerPacket(P::PlayerList, badList, kSpec).status,
        ports::LocalPlayerRemapStatus::Failed
    );
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::AddPlayer, badAddPlayer, kSpec).status,
        ports::LocalPlayerRemapStatus::Failed
    );
    EXPECT_EQ(codec.remapLocalPlayerPacket(P::Emote, badEmote, kSpec).status, ports::LocalPlayerRemapStatus::Failed);
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::PlayerSkin, badSkin, kSpec).status,
        ports::LocalPlayerRemapStatus::Failed
    );

    auto const validList = buildPlayerListAddPayload(kLocalUuid, 42, "Local", "");
    auto const mapped    = codec.remapLocalPlayerPacket(P::PlayerList, validList, kSpec);
    ASSERT_EQ(mapped.status, ports::LocalPlayerRemapStatus::Remapped);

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
    ScopedPlayerListSkinTrustCodec scopedCodec;
    auto const&                    codec = ports::packetCodec();

    std::string const untrusted = buildPlayerListAddPayload(kLocalUuid, 42, "Local", std::string_view("\x00", 1));
    auto const        trusted   = codec.setPlayerListSkinsTrusted(untrusted, true);
    ASSERT_EQ(trusted.status, ports::PacketTransformStatus::Changed);
    ASSERT_TRUE(trusted.changed());
    EXPECT_EQ(trusted.payload, buildPlayerListAddPayload(kLocalUuid, 42, "Local", std::string_view("\x01", 1)));

    EXPECT_EQ(codec.setPlayerListSkinsTrusted(trusted.payload, true).status, ports::PacketTransformStatus::Unchanged);

    auto const reverted = codec.setPlayerListSkinsTrusted(trusted.payload, false);
    ASSERT_EQ(reverted.status, ports::PacketTransformStatus::Changed);
    EXPECT_EQ(reverted.payload, untrusted);
    EXPECT_EQ(codec.setPlayerListSkinsTrusted(reverted.payload, false).status, ports::PacketTransformStatus::Unchanged);
}

TEST(LocalPlayerRemapParityTest, StartGameAndUpdateTradeRemapAndStatusClassification) {
    ScopedFakePacketCodec scopedCodec;
    auto const&           codec = ports::packetCodec();

    // StartGame remaps uniqueId and runtimeId independently or together.
    expectRemap(P::StartGame, buildStartGamePayload(42, 7), buildStartGamePayload(kTargetU, kTargetR));
    expectRemap(P::StartGame, buildStartGamePayload(42, 99), buildStartGamePayload(kTargetU, 99));
    expectRemap(P::StartGame, buildStartGamePayload(99, 7), buildStartGamePayload(99, kTargetR));
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::StartGame, buildStartGamePayload(99, 88), kSpec).status,
        ports::LocalPlayerRemapStatus::NotMatched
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
        codec.remapLocalPlayerPacket(P::UpdateTrade, makeTrade(99, 88), kSpec).status,
        ports::LocalPlayerRemapStatus::NotMatched
    );

    // Status classification: NotApplicable, SourceUnresolved, Unsupported.
    ports::LocalPlayerRemapSpec const uuidOnly{.sourceUuid = kLocalUuid, .targetUuid = kTargetG};
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::StartGame, buildStartGamePayload(42, 7), uuidOnly).status,
        ports::LocalPlayerRemapStatus::SourceUnresolved
    );
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::UpdateTrade, makeTrade(42, 99), uuidOnly).status,
        ports::LocalPlayerRemapStatus::SourceUnresolved
    );
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::StartGame, buildStartGamePayload(42, 7), kSpec, 1u).status,
        ports::LocalPlayerRemapStatus::Unsupported
    );
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::UpdateTrade, makeTrade(42, 99), kSpec, 1u).status,
        ports::LocalPlayerRemapStatus::Unsupported
    );
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::SetTime, "x", kSpec).status,
        ports::LocalPlayerRemapStatus::NotApplicable
    );
}

TEST(LocalPlayerRemapParityTest, PlayerListUnknownActionFailsAndRemoveWithoutUuidIsSourceUnresolved) {
    ScopedFakePacketCodec scopedCodec;
    auto const&           codec = ports::packetCodec();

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
            codec.remapLocalPlayerPacket(P::PlayerList, badPayload, kSpec).status,
            ports::LocalPlayerRemapStatus::Failed
        );
        EXPECT_EQ(codec.setPlayerListSkinsTrusted(badPayload, true).status, ports::PacketTransformStatus::Invalid);

        std::vector<ports::PlayerListEntrySummary> out{
            ports::PlayerListEntrySummary{.uuid = kOtherUuid, .uniqueId = 777, .name = "Keep", .isRemove = false}
        };
        EXPECT_FALSE(codec.parsePlayerListEntries(badPayload, out));
        ASSERT_EQ(out.size(), 1u);
        EXPECT_EQ(out[0].uniqueId, 777);
        EXPECT_EQ(out[0].name, "Keep");
    }

    // Remove entry without sourceUuid reports SourceUnresolved.
    ports::LocalPlayerRemapSpec const uniqueOnly{.sourceUniqueId = int64_t{42}, .targetUniqueId = kTargetU};
    ByteBuffer                        cerealRemove;
    cerealRemove.writeUnsignedVarInt(1u);
    cerealRemove.writeByte(0u);
    cerealRemove.writeByte(1u);
    cerealRemove.write(kLocalUuid.data(), kLocalUuid.size());
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::PlayerList, cerealRemove.view(), uniqueOnly).status,
        ports::LocalPlayerRemapStatus::SourceUnresolved
    );

    ByteBuffer flatRemove;
    flatRemove.writeByte(1u);
    flatRemove.writeUnsignedVarInt(1u);
    flatRemove.write(kLocalUuid.data(), kLocalUuid.size());
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(P::PlayerList, flatRemove.view(), uniqueOnly).status,
        ports::LocalPlayerRemapStatus::SourceUnresolved
    );
}

} // namespace
} // namespace playback::core::recording
