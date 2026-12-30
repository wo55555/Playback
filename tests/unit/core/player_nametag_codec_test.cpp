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

TEST(PlayerNametagCodecTest, ParsesLowAndHighActorFlagsInBothLayouts) {
    auto const appendVarUInt = [](std::string& bytes, std::uint64_t value) {
        while (value >= 0x80) {
            bytes.push_back(static_cast<char>((value & 0x7f) | 0x80));
            value >>= 7;
        }
        bytes.push_back(static_cast<char>(value));
    };
    auto const buildFlags = [&](
                                std::uint64_t                runtimeId,
                                std::optional<std::uint64_t> low,
                                std::optional<std::uint64_t> high,
                                bool                         duplicate
                            ) {
        std::string meta(1, '\0');
        auto const  appendLong = [&](std::uint32_t key, std::uint64_t bits) {
            ++meta.front();
            appendVarUInt(meta, key);
            appendVarUInt(meta, 7); // ItemType::Long
            if (duplicate) appendVarUInt(meta, 7);
            appendVarUInt(meta, (bits << 1) ^ (std::uint64_t{0} - (bits >> 63)));
        };
        if (low) appendLong(kActorDataKeyFlags, *low);
        if (high) appendLong(kActorDataKeyFlags2, *high);
        return buildPlayerNametagSetActorData(runtimeId, meta);
    };

    constexpr std::uint64_t kLowFlags = (std::uint64_t{1} << kActorFlagSneaking)
                                      | (std::uint64_t{1} << kActorFlagSprinting)
                                      | (std::uint64_t{1} << kActorFlagUsingItem)
                                      | (std::uint64_t{1} << kActorFlagGliding)
                                      | (std::uint64_t{1} << kActorFlagSwimming);
    constexpr std::uint64_t kHighFlags = (std::uint64_t{1} << (kActorFlagSleeping - 64))
                                       | (std::uint64_t{1} << (kActorFlagCrawling - 64));
    static_assert(kHighFlags == ((std::uint64_t{1} << 12) | (std::uint64_t{1} << 50)));

    for (bool duplicate : {false, true}) {
        auto const both = parseActorFlagsBoth(buildFlags(7, kLowFlags, kHighFlags, duplicate), duplicate);
        ASSERT_TRUE(both.has_value());
        ASSERT_TRUE(both->low.has_value());
        ASSERT_TRUE(both->high.has_value());
        EXPECT_EQ(*both->low, kLowFlags);
        EXPECT_EQ(*both->high, kHighFlags);

        auto const lowOnly = parseActorFlagsBoth(buildFlags(7, kLowFlags, std::nullopt, duplicate), duplicate);
        ASSERT_TRUE(lowOnly.has_value());
        ASSERT_TRUE(lowOnly->low.has_value());
        EXPECT_EQ(*lowOnly->low, kLowFlags);
        EXPECT_FALSE(lowOnly->high.has_value());

        auto const highOnly = parseActorFlagsBoth(buildFlags(7, std::nullopt, kHighFlags, duplicate), duplicate);
        ASSERT_TRUE(highOnly.has_value());
        EXPECT_FALSE(highOnly->low.has_value());
        ASSERT_TRUE(highOnly->high.has_value());
        EXPECT_EQ(*highOnly->high, kHighFlags);

        EXPECT_FALSE(parseActorFlagsBoth(buildFlags(7, kLowFlags, kHighFlags, !duplicate), duplicate).has_value());
        EXPECT_FALSE(parseActorFlagsBoth(buildDataItemTypeProbePayload(duplicate), duplicate).has_value());
    }

    EXPECT_FALSE(parseActorFlagsBoth({}).has_value());
    auto truncated = buildFlags(7, kLowFlags, kHighFlags, false);
    truncated.pop_back();
    EXPECT_FALSE(parseActorFlagsBoth(truncated, false).has_value());
    EXPECT_FALSE(parseActorFlagsBoth(raw("\x07\x01\x00\x05\x00\x00\x00"), false).has_value());
    EXPECT_FALSE(parseActorFlagsBoth(buildFlags(7, kLowFlags, std::nullopt, false) + raw("\x00"), false).has_value());
}

TEST(PlayerNametagCodecTest, SkipsValidNetworkNbtCompoundDataItemInBothLayouts) {
    auto const appendVarUInt = [](std::string& bytes, std::uint64_t value) {
        while (value >= 0x80) {
            bytes.push_back(static_cast<char>((value & 0x7f) | 0x80));
            value >>= 7;
        }
        bytes.push_back(static_cast<char>(value));
    };
    auto const appendZigZag32 = [&](std::string& bytes, std::int32_t value) {
        auto const bits = static_cast<std::uint32_t>(value);
        appendVarUInt(bytes, (bits << 1) ^ (std::uint32_t{0} - (bits >> 31)));
    };
    auto const appendZigZag64 = [&](std::string& bytes, std::int64_t value) {
        auto const bits = static_cast<std::uint64_t>(value);
        appendVarUInt(bytes, (bits << 1) ^ (std::uint64_t{0} - (bits >> 63)));
    };
    auto const appendNbtName = [&](std::string& bytes, std::string_view name) {
        appendVarUInt(bytes, name.size());
        bytes.append(name);
    };
    auto const buildCompoundFollowedByValidItems = [&](std::string_view nbtPayload, bool duplicate) {
        std::string meta;
        appendVarUInt(meta, 4); // Compound, Flags, Flags2, AirSupply
        appendVarUInt(meta, 50);
        appendVarUInt(meta, 5); // ItemType::Compound
        if (duplicate) appendVarUInt(meta, 5);
        meta.append(nbtPayload);

        constexpr std::uint64_t kFlags  = std::uint64_t{1} << kActorFlagSneaking;
        constexpr std::uint64_t kFlags2 = std::uint64_t{1} << (kActorFlagSleeping - 64);
        appendVarUInt(meta, kActorDataKeyFlags);
        appendVarUInt(meta, 7);
        if (duplicate) appendVarUInt(meta, 7);
        appendZigZag64(meta, static_cast<std::int64_t>(kFlags));

        appendVarUInt(meta, kActorDataKeyFlags2);
        appendVarUInt(meta, 7);
        if (duplicate) appendVarUInt(meta, 7);
        appendZigZag64(meta, static_cast<std::int64_t>(kFlags2));

        appendVarUInt(meta, kActorDataKeyAirSupply);
        appendVarUInt(meta, 1);
        if (duplicate) appendVarUInt(meta, 1);
        meta.append(raw("\x2c\x01"));
        return buildPlayerNametagSetActorData(7, meta);
    };

    // Build a network NBT Compound covering all tag types (including BedPosition-style nested compound).
    std::string richNbt;
    richNbt.push_back(0x0a); // TAG_Compound
    appendNbtName(richNbt, "root");
    // TAG_Byte
    richNbt.push_back(0x01);
    appendNbtName(richNbt, "b");
    richNbt.push_back(0x7f);
    // TAG_Short (LE i16)
    richNbt.push_back(0x02);
    appendNbtName(richNbt, "s");
    richNbt.append(raw("\xfe\xff"));
    // TAG_Int (ZigZag VarInt32)
    richNbt.push_back(0x03);
    appendNbtName(richNbt, "i");
    appendZigZag32(richNbt, -123456);
    // TAG_Long (ZigZag VarInt64)
    richNbt.push_back(0x04);
    appendNbtName(richNbt, "l");
    appendZigZag64(richNbt, -9876543210123LL);
    // TAG_Float (LE f32)
    richNbt.push_back(0x05);
    appendNbtName(richNbt, "f");
    richNbt.append(raw("\x00\x00\x80\x3f"));
    // TAG_Double (LE f64)
    richNbt.push_back(0x06);
    appendNbtName(richNbt, "d");
    richNbt.append(raw("\x00\x00\x00\x00\x00\x00\xf0\x3f"));
    // TAG_ByteArray (ZigZag VarInt32 len + bytes)
    richNbt.push_back(0x07);
    appendNbtName(richNbt, "ba");
    appendZigZag32(richNbt, 3);
    richNbt.append(raw("\x01\x02\x03"));
    // TAG_String (UVarInt32 len + bytes)
    richNbt.push_back(0x08);
    appendNbtName(richNbt, "str");
    appendNbtName(richNbt, "bed");
    // Empty TAG_List of TAG_End
    richNbt.push_back(0x09);
    appendNbtName(richNbt, "le");
    richNbt.push_back(0x00); // TAG_End
    appendZigZag32(richNbt, 0);
    // TAG_List of TAG_Int
    richNbt.push_back(0x09);
    appendNbtName(richNbt, "li");
    richNbt.push_back(0x03); // TAG_Int
    appendZigZag32(richNbt, 2);
    appendZigZag32(richNbt, -5);
    appendZigZag32(richNbt, 42);
    // TAG_List of TAG_Compound
    richNbt.push_back(0x09);
    appendNbtName(richNbt, "lc");
    richNbt.push_back(0x0a); // TAG_Compound
    appendZigZag32(richNbt, 1);
    richNbt.push_back(0x01);
    appendNbtName(richNbt, "ok");
    richNbt.push_back(0x01);
    richNbt.push_back(0x00); // TAG_End
    // Nested TAG_Compound (e.g. BedPosition)
    richNbt.push_back(0x0a);
    appendNbtName(richNbt, "BedPosition");
    richNbt.push_back(0x03);
    appendNbtName(richNbt, "x");
    appendZigZag32(richNbt, 100);
    richNbt.push_back(0x03);
    appendNbtName(richNbt, "y");
    appendZigZag32(richNbt, 72);
    richNbt.push_back(0x03);
    appendNbtName(richNbt, "z");
    appendZigZag32(richNbt, -50);
    richNbt.push_back(0x00); // TAG_End (BedPosition)
    // TAG_IntArray (ZigZag VarInt32 len + len * ZigZag VarInt32)
    richNbt.push_back(0x0b);
    appendNbtName(richNbt, "ia");
    appendZigZag32(richNbt, 2);
    appendZigZag32(richNbt, -1);
    appendZigZag32(richNbt, 1024);
    // TAG_LongArray (ZigZag VarInt32 len + len * ZigZag VarInt64)
    richNbt.push_back(0x0c);
    appendNbtName(richNbt, "la");
    appendZigZag32(richNbt, 2);
    appendZigZag64(richNbt, -10000000000LL);
    appendZigZag64(richNbt, 10000000000LL);
    richNbt.push_back(0x00); // TAG_End (root)

    constexpr std::uint64_t kExpectedFlags  = std::uint64_t{1} << kActorFlagSneaking;
    constexpr std::uint64_t kExpectedFlags2 = std::uint64_t{1} << (kActorFlagSleeping - 64);

    std::string const emptyNbt = raw("\x0a\x00\x00");
    for (std::string_view nbt : {std::string_view(emptyNbt), std::string_view(richNbt)}) {
        for (bool duplicate : {false, true}) {
            auto const payload = buildCompoundFollowedByValidItems(nbt, duplicate);
            auto const air     = parseActorAir(payload, duplicate);
            ASSERT_TRUE(air.has_value());
            EXPECT_EQ(air->runtimeId, 7u);
            ASSERT_TRUE(air->air.airSupply.has_value());
            EXPECT_EQ(*air->air.airSupply, 300);

            auto const flags = parseActorFlags(payload, duplicate);
            ASSERT_TRUE(flags.has_value());
            EXPECT_EQ(*flags, kExpectedFlags);

            auto const both = parseActorFlagsBoth(payload, duplicate);
            ASSERT_TRUE(both.has_value());
            ASSERT_TRUE(both->low.has_value());
            ASSERT_TRUE(both->high.has_value());
            EXPECT_EQ(*both->low, kExpectedFlags);
            EXPECT_EQ(*both->high, kExpectedFlags2);
        }
    }
}

TEST(PlayerNametagCodecTest, FailsClosedOnMalformedOrTooDeepNetworkNbtCompound) {
    auto const appendVarUInt = [](std::string& bytes, std::uint64_t value) {
        while (value >= 0x80) {
            bytes.push_back(static_cast<char>((value & 0x7f) | 0x80));
            value >>= 7;
        }
        bytes.push_back(static_cast<char>(value));
    };
    auto const buildWithNbt = [&](std::string_view nbtPayload, bool duplicate) {
        std::string meta;
        appendVarUInt(meta, 2); // Compound, Flags
        appendVarUInt(meta, 50);
        appendVarUInt(meta, 5); // ItemType::Compound
        if (duplicate) appendVarUInt(meta, 5);
        meta.append(nbtPayload);

        constexpr std::uint64_t kFlags = std::uint64_t{1} << kActorFlagSneaking;
        appendVarUInt(meta, kActorDataKeyFlags);
        appendVarUInt(meta, 7);
        if (duplicate) appendVarUInt(meta, 7);
        appendVarUInt(meta, (kFlags << 1) ^ (std::uint64_t{0} - (kFlags >> 63)));
        return buildPlayerNametagSetActorData(7, meta);
    };

    // Build a compound nested 64 levels inside the root (depth 64 hits kMaxNbtDepth).
    std::string tooDeepCompound = raw("\x0a\x00");
    for (int i = 0; i < 64; ++i) {
        tooDeepCompound.append(raw("\x0a\x00"));
    }
    tooDeepCompound.append(65, '\0');

    // Build a list nested 64 levels inside the root compound (root=0, first list=1, ..., 64th list=64 hits kMaxNbtDepth).
    std::string tooDeepList = raw("\x0a\x00\x09\x00\x09\x02");
    for (int i = 0; i < 63; ++i) {
        tooDeepList.append(raw("\x09\x02")); // nested TAG_List element of length 1 (no tag header/name)
    }
    tooDeepList.append(raw("\x00\x00\x00")); // empty TAG_End list + root TAG_End

    // Build a valid compound nested at max allowed depth (63 levels inside root).
    std::string maxAllowedDepth = raw("\x0a\x00");
    for (int i = 0; i < 63; ++i) {
        maxAllowedDepth.append(raw("\x0a\x00"));
    }
    maxAllowedDepth.append(64, '\0');
    EXPECT_TRUE(parseActorFlags(buildWithNbt(maxAllowedDepth, false), false).has_value());

    std::string const invalidCases[] = {
        raw("\x00"),                                     // Wrong root tag (TAG_End)
        raw("\x01\x00\x00"),                             // Wrong root tag (TAG_Byte)
        raw("\x0a\x05" "ab"),                            // Truncated root name
        raw("\x0a\x00"),                                 // Missing TAG_End
        raw("\x0a\x00\x0d\x00\x00"),                     // Unknown child tag type 13
        raw("\x0a\x00\x07\x00\x01\x00"),                 // Negative TAG_ByteArray length (-1)
        raw("\x0a\x00\x07\x00\x0a\x01\x02\x00"),         // Truncated TAG_ByteArray (len 5, only 2 bytes)
        raw("\x0a\x00\x08\x00\x0a\x61\x00"),             // Truncated TAG_String
        raw("\x0a\x00\x09\x00\x00\x02\x00"),             // Non-empty TAG_List of TAG_End
        raw("\x0a\x00\x09\x00\x0d\x00\x00"),             // Unknown TAG_List elemType 13
        raw("\x0a\x00\x09\x00\x01\x01\x00"),             // Negative TAG_List length (-1)
        raw("\x0a\x00\x0b\x00\x01\x00"),                 // Negative TAG_IntArray length (-1)
        raw("\x0a\x00\x0c\x00\x01\x00"),                 // Negative TAG_LongArray length (-1)
        raw("\x0a\x00\x02\x00\x01"),                     // Truncated TAG_Short
        raw("\x0a\x00\x05\x00\x01\x02"),                 // Truncated TAG_Float
        raw("\x0a\x00\x06\x00\x01\x02\x03\x04"),         // Truncated TAG_Double
        tooDeepCompound,
        tooDeepList,
    };

    for (auto const& bad : invalidCases) {
        for (bool duplicate : {false, true}) {
            auto const payload = buildWithNbt(bad, duplicate);
            EXPECT_FALSE(parseActorAir(payload, duplicate).has_value());
            EXPECT_FALSE(parseActorFlags(payload, duplicate).has_value());
            EXPECT_FALSE(parseActorFlagsBoth(payload, duplicate).has_value());
        }
    }
}

} // namespace
} // namespace playback::core::protocol
