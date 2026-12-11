// The weather and time resolvers read two immediates out of the 1.26.66.1 library. These fixtures
// are the instruction words copied from that library (RX vaddr equals the file offset), fed to the
// production decoders. The Android test binaries have no library fixture, so this is the check.

#include <array>
#include <cstddef>
#include <cstdint>

#include "playback/platform/android/runtime/AndroidGameAnchors.h"

#include "testing/test_framework.h"

namespace {

// Dimension constructor tail, file offset 0x10b39f58..0x10b39f78. The Weather constructor is the
// `bl` at +0x14 (target 0x10aa0618); the pointer store is the `str` immediately after it. The
// `ldr` at +0x18 reloads the field the constructor itself wrote (Weather's own Level* at +0x58 is
// the same kind of store, and is the wrong one).
constexpr std::array<uint32_t, 9> kDimensionCtorTail = {
    0x52800D00u, // +0x00 movz w0, #0x68
    0x94AA6941u, // +0x04 bl operator new
    0xAA1303E1u, // +0x08 mov x1, x19
    0xAA1A03E2u, // +0x0c mov x2, x26
    0xAA0003FBu, // +0x10 mov x27, x0
    0x97FD99ABu, // +0x14 bl Weather::Weather
    0xF940DE60u, // +0x18 ldr x0, [x19, #0x1b8]
    0xF900DE7Bu, // +0x1c str x27, [x19, #0x1b8]
    0xB4000080u, // +0x20 cbz
};

// ClientLevel vtable slot 403, file offset 0xa33bff0: the getter setTime's `blr` lands on.
constexpr std::array<uint32_t, 2> kTimeManagerGetter = {
    0xF943B400u, // ldr x0, [x0, #0x768]
    0xD65F03C0u, // ret
};

// The `str s0` pair the Weather target decoder matches (slot 26, file offset 0x10aa0bb0).
constexpr uint32_t kRainStore      = 0xBD003C00u; // str s0, [x0, #0x3c]
constexpr uint32_t kLightningStore = 0xBD004800u; // str s0, [x0, #0x48]

TEST(AndroidGameAnchorsWeatherTest, DimensionCtorStoreIsTheWeatherPointer) {
    auto const off = playback::platform::android::arm64decode::dimensionWeatherStore(
        kDimensionCtorTail.data(), kDimensionCtorTail.size()
    );
    ASSERT_TRUE(off.has_value());
    // The reload before the store, and the Weather constructor's own Level* store at +0x58, are both
    // the wrong store.
    EXPECT_EQ(*off, 0x1b8);
}

TEST(AndroidGameAnchorsWeatherTest, TimeManagerGetterIsTheSlot403Load) {
    auto const off = playback::platform::android::arm64decode::timeManagerLoad(
        kTimeManagerGetter.data(), kTimeManagerGetter.size()
    );
    ASSERT_TRUE(off.has_value());
    EXPECT_EQ(*off, 0x768);
}

TEST(AndroidGameAnchorsWeatherTest, WeatherTargetStoresKeepTheirImmediates) {
    auto const rain      = playback::platform::android::arm64decode::strS(kRainStore);
    auto const lightning = playback::platform::android::arm64decode::strS(kLightningStore);
    ASSERT_TRUE(rain.has_value());
    ASSERT_TRUE(lightning.has_value());
    EXPECT_EQ(rain->off, 0x3c);
    EXPECT_EQ(lightning->off, 0x48);
}

TEST(AndroidGameAnchorsWeatherTest, RejectsADifferentEncoding) {
    EXPECT_FALSE(playback::platform::android::arm64decode::ldrX(0xD65F03C0u).has_value());
    EXPECT_FALSE(playback::platform::android::arm64decode::strX(0xD65F03C0u).has_value());
    EXPECT_FALSE(playback::platform::android::arm64decode::strS(0xD65F03C0u).has_value());
    EXPECT_FALSE(playback::platform::android::arm64decode::timeManagerLoad(kDimensionCtorTail.data(), 2u).has_value());
}

} // namespace
