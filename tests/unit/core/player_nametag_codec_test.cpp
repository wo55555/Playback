#include "playback/core/protocol/PlayerNametagCodec.h"

#include <cstddef>
#include <limits>
#include <string>

#include "testing/test_framework.h"

namespace playback::core::protocol {
namespace {

template <std::size_t N>
std::string raw(char const (&s)[N]) {
    return std::string(s, N - 1);
}

TEST(PlayerNametagCodecTest, RecognizesOnlyExactLegacyPlaceholderNames) {
    EXPECT_TRUE(isLegacyPlaybackPlaceholderName("__playback_12345678-1234-5678-9abc-def012345678"));
    EXPECT_TRUE(isLegacyPlaybackPlaceholderName("__playback_12345678-1234-5678-9ABC-DEF012345678"));
    EXPECT_FALSE(isLegacyPlaybackPlaceholderName(""));
    EXPECT_FALSE(isLegacyPlaybackPlaceholderName("Alex"));
    EXPECT_FALSE(isLegacyPlaybackPlaceholderName("__playback_short"));
    EXPECT_FALSE(isLegacyPlaybackPlaceholderName("__playback_12345678-1234-5678-9abc-def01234567g"));
    EXPECT_FALSE(isLegacyPlaybackPlaceholderName("__playback_12345678-1234-5678-9abc-def012345678_extra"));
}

TEST(PlayerNametagCodecTest, RejectsLegacyPlaceholderForNametagAndSpawn) {
    constexpr auto placeholder = "__playback_12345678-1234-5678-9abc-def012345678";
    EXPECT_FALSE(isValidPlayerNametag(placeholder));
    EXPECT_TRUE(isValidPlayerNametag("Alex"));
    EXPECT_EQ(resolveSpawnPlayerName(placeholder, 42), "Player 42");
}

TEST(PlayerNametagCodecTest, EnforcesNametagByteLengthLimits) {
    std::string const limit(256, 'x');
    EXPECT_FALSE(isValidPlayerNametag({}));
    EXPECT_TRUE(isValidPlayerNametag(raw("a\0b")));
    EXPECT_TRUE(isValidPlayerNametag(limit));
    EXPECT_FALSE(isValidPlayerNametag(limit + "x"));
    EXPECT_EQ(resolveSpawnPlayerName(limit, 42), limit);
    EXPECT_EQ(resolveSpawnPlayerName({}, -7), "Player -7");
    EXPECT_EQ(resolveSpawnPlayerName(limit + "x", 42), "Player 42");

    PlayerNametagInput input;
    input.candidateName = limit;
    EXPECT_EQ(encodePlayerNametagMetadata(input), raw("\x02\x04\x04\x80\x02") + limit + raw("\x51\x00\x01"));
}

TEST(PlayerNametagCodecTest, MergingPreservesSignAndUnrelatedBits) {
    auto const sign = std::numeric_limits<std::int64_t>::min();
    EXPECT_EQ(mergeNametagVisibilityFlags(sign | 0x4012), sign | 0xc012);
    EXPECT_EQ(mergeNametagVisibilityFlags(0x8001), 0xc001);
    EXPECT_EQ(mergeNametagVisibilityFlags(-1), -1);
    PlayerNametagInput input;
    input.existingLowFlags = -1;
    EXPECT_EQ(encodePlayerNametagMetadata(input), raw("\x02\x00\x07\x01\x51\x00\x01"));
}

TEST(PlayerNametagCodecTest, SnapshotEncodesBothDataItemLayoutsInKeyOrder) {
    PlayerNametagInput input;
    input.existingLowFlags   = 1;
    input.liveNameState      = LiveNametagState::NonEmpty;
    input.existingAlwaysShow = 1;
    input.candidateName      = "Jo";
    input.airSupply          = -2;
    input.airSupplyMax       = 300;
    EXPECT_EQ(
        encodePlayerNametagMetadata(input),
        raw("\x05\x00\x07\x82\x80\x06\x04\x04\x02Jo\x07\x01\xfe\xff\x2a\x01\x2c\x01\x51\x00\x01")
    );
    input.duplicateDataItemType = true;
    EXPECT_EQ(
        encodePlayerNametagMetadata(input),
        raw("\x05\x00\x07\x07\x82\x80\x06\x04\x04\x04\x02Jo"
            "\x07\x01\x01\xfe\xff\x2a\x01\x01\x2c\x01\x51\x00\x00\x01")
    );
}

TEST(PlayerNametagCodecTest, SnapshotOmitsMissingFlagsAndEncodesAirIndependently) {
    PlayerNametagInput input;
    input.airSupplyMax = 0;
    EXPECT_EQ(encodePlayerNametagMetadata(input), raw("\x02\x2a\x01\x00\x00\x51\x00\x01"));
    input.airSupplyMax.reset();
    input.airSupply = 1;
    EXPECT_EQ(encodePlayerNametagMetadata(input), raw("\x02\x07\x01\x01\x00\x51\x00\x01"));
}

TEST(PlayerNametagCodecTest, RepairPreservesFormattedOrUnreadableNameAndOmitsAir) {
    PlayerNametagInput input;
    input.mode               = PlayerNametagMode::SpawnRepair;
    input.candidateName      = "Plain";
    input.airSupply          = 1;
    input.airSupplyMax       = 300;
    input.existingLowFlags   = 0;
    input.existingAlwaysShow = 1;
    for (auto state : {LiveNametagState::NonEmpty, LiveNametagState::Unreadable}) {
        input.liveNameState = state;
        EXPECT_EQ(encodePlayerNametagMetadata(input), raw("\x02\x00\x07\x80\x80\x06\x51\x00\x01"));
    }
}

TEST(PlayerNametagCodecTest, RepairWritesOnlyConfirmedEmptyNameWithValidCandidate) {
    PlayerNametagInput input;
    input.mode               = PlayerNametagMode::SpawnRepair;
    input.liveNameState      = LiveNametagState::Empty;
    input.existingAlwaysShow = 1;
    input.candidateName      = "Jo";
    EXPECT_EQ(encodePlayerNametagMetadata(input), raw("\x02\x04\x04\x02Jo\x51\x00\x01"));
    std::string const oversized(257, 'x');
    input.candidateName = oversized;
    EXPECT_TRUE(encodePlayerNametagMetadata(input).empty());
    input.candidateName = {};
    EXPECT_TRUE(encodePlayerNametagMetadata(input).empty());
}

TEST(PlayerNametagCodecTest, NameRepairRetainsVisibleFlagsAndDuplicatesEachType) {
    PlayerNametagInput input;
    input.mode                  = PlayerNametagMode::SpawnRepair;
    input.liveNameState         = LiveNametagState::Empty;
    input.existingLowFlags      = 0xc001;
    input.existingAlwaysShow    = 1;
    input.candidateName         = "Jo";
    input.duplicateDataItemType = true;
    EXPECT_EQ(
        encodePlayerNametagMetadata(input),
        raw("\x03\x00\x07\x07\x82\x80\x06\x04\x04\x04\x02Jo\x51\x00\x00\x01")
    );
}

TEST(PlayerNametagCodecTest, RepairSkipsAlreadyVisibleActorsAndRepairsMissingAlwaysShow) {
    PlayerNametagInput input;
    input.mode               = PlayerNametagMode::SpawnRepair;
    input.candidateName      = "Jo";
    input.existingLowFlags   = 0xc001;
    input.existingAlwaysShow = 1;
    EXPECT_TRUE(encodePlayerNametagMetadata(input).empty());
    input.existingLowFlags.reset();
    EXPECT_TRUE(encodePlayerNametagMetadata(input).empty());
    input.existingAlwaysShow = 2;
    EXPECT_TRUE(encodePlayerNametagMetadata(input).empty());
    input.existingAlwaysShow = 0;
    EXPECT_EQ(encodePlayerNametagMetadata(input), raw("\x01\x51\x00\x01"));
    input.existingAlwaysShow.reset();
    EXPECT_EQ(encodePlayerNametagMetadata(input), raw("\x01\x51\x00\x01"));
}

TEST(PlayerNametagCodecTest, ActorDataFramesBinaryMetadataWithWideRuntimeIdAndEmptyProperties) {
    EXPECT_TRUE(buildPlayerNametagSetActorData(1, {}).empty());
    EXPECT_EQ(
        buildPlayerNametagSetActorData(std::uint64_t{1} << 35, raw("\x01\x51\x00\x01")),
        raw("\x80\x80\x80\x80\x80\x01\x01\x51\x00\x01\x00\x00\x00")
    );
}

TEST(PlayerNametagCodecTest, ProbeContainsOneZeroAirSupplyInBothLayouts) {
    EXPECT_EQ(buildDataItemTypeProbePayload(false), raw("\x00\x01\x07\x01\x00\x00\x00\x00\x00"));
    EXPECT_EQ(buildDataItemTypeProbePayload(true), raw("\x00\x01\x07\x01\x01\x00\x00\x00\x00\x00"));
}

} // namespace
} // namespace playback::core::protocol
