#include "playback/platform/android/mc/AddressNorm.h"
#include "testing/test_framework.h"

#include <cstdint>

namespace playback::platform::android {
namespace {

constexpr std::uintptr_t kAddress = 0x0000007123456789ULL;
constexpr std::uintptr_t kTagged  = 0xB400007123456789ULL;
constexpr std::uintptr_t kTagOnly = 0xFF00000000000000ULL;

TEST(AddressNormTest, NullAndUntaggedAddresses) {
    EXPECT_EQ(mc::stripTag(std::uintptr_t{0}), 0U);
    EXPECT_EQ(mc::stripTag(nullptr), 0U);
    EXPECT_EQ(mc::stripTag(kAddress), kAddress);
    EXPECT_EQ(mc::addressTag(kAddress), 0U);
    EXPECT_FALSE(mc::hasAddressTag(kAddress));
}

TEST(AddressNormTest, RemovesOnlyTheTopByte) {
    EXPECT_EQ(mc::stripTag(0x0100007123456789ULL), kAddress);
    EXPECT_EQ(mc::stripTag(kTagged), kAddress);
    EXPECT_EQ(mc::stripTag(0xF000007123456789ULL), kAddress);
    EXPECT_EQ(mc::stripTag(0xFF00007123456789ULL), kAddress);
    EXPECT_EQ(mc::stripTag(0xFFABCDEF01234567ULL), 0x00ABCDEF01234567ULL);
    EXPECT_EQ(mc::stripTag(kTagOnly), 0U);
    EXPECT_EQ(mc::addressTag(kTagged), 0xB4U);
    EXPECT_EQ(mc::addressTag(kTagOnly), 0xFFU);
    EXPECT_TRUE(mc::hasAddressTag(kTagged));
}

TEST(AddressNormTest, NormalizesBothRangeBoundsAndExcludesEnd) {
    EXPECT_TRUE(mc::isNormalizedAddressInRange(kTagged, kAddress - 1, kAddress + 1));
    EXPECT_TRUE(mc::isNormalizedAddressInRange(kAddress, kTagged, kAddress + 1));
    EXPECT_FALSE(mc::isNormalizedAddressInRange(kAddress, kAddress - 1, kTagged));
    EXPECT_FALSE(mc::isNormalizedAddressInRange(kTagged, kAddress + 1, kAddress + 2));
}

TEST(AddressNormTest, RejectsNullAndInvalidRanges) {
    EXPECT_FALSE(mc::isNormalizedAddressInRange(0, 0, 1));
    EXPECT_FALSE(mc::isNormalizedAddressInRange(kTagOnly, 0, 1));
    EXPECT_FALSE(mc::isNormalizedAddressInRange(kAddress, kAddress, kTagged));
    EXPECT_FALSE(mc::isNormalizedAddressInRange(kAddress, kAddress + 1, kTagged));
}

TEST(AddressNormTest, EqualityIgnoresOnlyTagBits) {
    EXPECT_TRUE(mc::normalizedAddressEquals(kTagged, kAddress));
    EXPECT_TRUE(mc::normalizedAddressEquals(kTagged, 0x0100007123456789ULL));
    EXPECT_TRUE(mc::normalizedAddressEquals(kTagOnly, 0));
    EXPECT_FALSE(mc::normalizedAddressEquals(kTagged, kAddress + 1));
}

TEST(AddressNormTest, ComparisonPreservesOriginalPointerBits) {
    auto const* ptr = reinterpret_cast<void const*>(kTagged);
    EXPECT_EQ(mc::stripTag(ptr), kAddress);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(ptr), kTagged);
}

} // namespace
} // namespace playback::platform::android
