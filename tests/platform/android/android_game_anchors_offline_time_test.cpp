// The ScreenView::render and ParticleSystemEngine::tick offset resolvers decode ARM64
// instruction windows out of libminecraftpe.so. These fixtures are real instruction words
// copied from the 1.26.66.1 and 1.26.52.3 libraries (RX vaddr equals file offset), fed
// directly to the production arm64decode helpers so the Android unit-test binary can verify
// them without a binary fixture.

#include <array>
#include <cstddef>
#include <cstdint>

#include "playback/platform/android/runtime/AndroidGameAnchors.h"

#include "testing/test_framework.h"

namespace {

// ScreenView::render steady_clock::now() window on 1.26.66.1 (0x9eae458..0x9eae490).
// Saves previous time (`ldr x8,[x19,#0x320]; str x8,[x19,#0x318]`), calls steady_clock::now()
// at index 2, then stores x0 back to `[x19, #0x320]` at index 11.
constexpr std::array<uint32_t, 14> kScreenViewRenderSteadyClock26661 = {
    0xF9419268u, // +0x00 ldr x8, [x19, #0x320]
    0xF9018E68u, // +0x04 str x8, [x19, #0x318]
    0x95255C9Au, // +0x08 bl  steady_clock::now() veneer (0xe8056c8)
    0x52994008u, // +0x0c mov w8, #0xca00
    0xBD435260u, // +0x10 ldr s0, [x19, #0x350]
    0xF941966Au, // +0x14 ldr x10, [x19, #0x328]
    0x72A77348u, // +0x18 movk w8, #0x3b9a, lsl #16
    0xF9006BFFu, // +0x1c str xzr, [sp, #0xd0]
    0x9E220101u, // +0x20 scvtf s1, x8
    0xF9418E68u, // +0x24 ldr x8, [x19, #0x318]
    0xF90063FFu, // +0x28 str xzr, [sp, #0xc0]
    0xF9019260u, // +0x2c str x0, [x19, #0x320]
    0xCB080008u, // +0x30 sub x8, x0, x8
    0x390323FFu, // +0x34 strb wzr, [sp, #0xc8]
};

// ScreenView::render steady_clock::now() window on 1.26.52.3 (0x9a8acc8..0x9a8ad00).
// Uses reloaded x27 as object base register with the same +0x320 / +0x318 field pair.
constexpr std::array<uint32_t, 14> kScreenViewRenderSteadyClock26523 = {
    0xF9419368u, // +0x00 ldr x8, [x27, #0x320]
    0xF9018F68u, // +0x04 str x8, [x27, #0x318]
    0x9528342Eu, // +0x08 bl  steady_clock::now() veneer (0xe497d88)
    0x52994008u, // +0x0c mov w8, #0xca00
    0xBD433360u, // +0x10 ldr s0, [x27, #0x330]
    0xF941976Au, // +0x14 ldr x10, [x27, #0x328]
    0x72A77348u, // +0x18 movk w8, #0x3b9a, lsl #16
    0xF90073FFu, // +0x1c str xzr, [sp, #0xe0]
    0x9E220101u, // +0x20 scvtf s1, x8
    0xF9418F68u, // +0x24 ldr x8, [x27, #0x318]
    0xF9006BFFu, // +0x28 str xzr, [sp, #0xd0]
    0xF9019360u, // +0x2c str x0, [x27, #0x320]
    0xCB080008u, // +0x30 sub x8, x0, x8
    0x390363FFu, // +0x34 strb wzr, [sp, #0xd8]
};

// ParticleSystemEngine::tick head on 1.26.66.1 (0xb060738..0xb0607b4).
// Saves `this` into x19 at index 13, calls steady_clock::now() at index 23, then checks
// `ldrb w8, [x19, #0xa0]; tbz w8, #0, ...; ldr x8, [x19, #0xa8]; str x0, [x19, #0xa8]`.
constexpr std::array<uint32_t, 30> kParticleEngineTickHead26661 = {
    0xD10303FFu, // +0x00 sub sp, sp, #0xc0
    0xFD002BE8u, // +0x04 str d8, [sp, #0x50]
    0xA9067BFDu, // +0x08 stp x29, x30, [sp, #0x60]
    0xA9076FFCu, // +0x0c stp x28, x27, [sp, #0x70]
    0xA90867FAu, // +0x10 stp x26, x25, [sp, #0x80]
    0xA9095FF8u, // +0x14 stp x24, x23, [sp, #0x90]
    0xA90A57F6u, // +0x18 stp x22, x21, [sp, #0xa0]
    0xA90B4FF4u, // +0x1c stp x20, x19, [sp, #0xb0]
    0x910183FDu, // +0x20 add x29, sp, #0x60
    0xD53BD055u, // +0x24 mrs x21, tpidr_el0
    0x2A0103F4u, // +0x28 mov w20, w1
    0x1E204008u, // +0x2c fmov s8, s0
    0xF94016A8u, // +0x30 ldr x8, [x21, #0x28]
    0xAA0003F3u, // +0x34 mov x19, x0
    0xF81E83A8u, // +0x38 stur x8, [x29, #-0x18]
    0x94022F14u, // +0x3c bl  ...
    0x6F00E400u, // +0x40 movi v0.2d, #0
    0xF0048208u, // +0x44 adrp x8, ...
    0x91106108u, // +0x48 add x8, x8, #0x418
    0xA9007D1Fu, // +0x4c stp xzr, xzr, [x8]
    0x52A7F008u, // +0x50 mov w8, #0x3f800000
    0xB90043E8u, // +0x54 str w8, [sp, #0x40]
    0xAD0103E0u, // +0x58 stp q0, q0, [sp, #0x20]
    0x94DE93CDu, // +0x5c bl  steady_clock::now() veneer
    0x39428268u, // +0x60 ldrb w8, [x19, #0xa0]
    0x36002168u, // +0x64 tbz w8, #0, ...
    0xF9405668u, // +0x68 ldr x8, [x19, #0xa8]
    0xF9005660u, // +0x6c str x0, [x19, #0xa8]
    0xCB080008u, // +0x70 sub x8, x0, x8
    0xF90007E8u, // +0x74 str x8, [sp, #8]
};

TEST(AndroidGameAnchorsOfflineTimeTest, DecodesScreenViewCurrentTimeOffsetAcrossVersions) {
    auto const off26661 = playback::platform::android::arm64decode::screenViewCurrentTimeOffset(
        kScreenViewRenderSteadyClock26661.data(),
        kScreenViewRenderSteadyClock26661.size(),
        2u
    );
    ASSERT_TRUE(off26661.has_value());
    EXPECT_EQ(*off26661, 0x320);

    auto const off26523 = playback::platform::android::arm64decode::screenViewCurrentTimeOffset(
        kScreenViewRenderSteadyClock26523.data(),
        kScreenViewRenderSteadyClock26523.size(),
        2u
    );
    ASSERT_TRUE(off26523.has_value());
    EXPECT_EQ(*off26523, 0x320);
}

TEST(AndroidGameAnchorsOfflineTimeTest, RejectsInvalidScreenViewTimeWindows) {
    // Mismatched previous-time store offset (`#0x310` instead of `#0x318`).
    auto badPrevStore = kScreenViewRenderSteadyClock26661;
    badPrevStore[1]   = 0xF9018A68u; // str x8, [x19, #0x310]
    EXPECT_FALSE(
        playback::platform::android::arm64decode::screenViewCurrentTimeOffset(
            badPrevStore.data(),
            badPrevStore.size(),
            2u
        )
            .has_value()
    );

    // Missing `str x0, [x19, #0x320]` after the `bl`.
    auto missingNowStore = kScreenViewRenderSteadyClock26661;
    missingNowStore[11]  = 0xD503201Fu; // nop
    EXPECT_FALSE(
        playback::platform::android::arm64decode::screenViewCurrentTimeOffset(
            missingNowStore.data(),
            missingNowStore.size(),
            2u
        )
            .has_value()
    );
}

TEST(AndroidGameAnchorsOfflineTimeTest, DecodesParticleEngineTimeOffsets) {
    auto const offs = playback::platform::android::arm64decode::particleEngineTimeOffsets(
        kParticleEngineTickHead26661.data(),
        kParticleEngineTickHead26661.size(),
        23u
    );
    ASSERT_TRUE(offs.has_value());
    EXPECT_EQ(offs->initializedOff, 0xa0);
    EXPECT_EQ(offs->lastTickTimeOff, 0xa8);

    // Also matches when tbz tests another bit (e.g., bit 4).
    auto tbzBit4 = kParticleEngineTickHead26661;
    tbzBit4[25]  = 0x36202168u; // tbz w8, #4, ...
    auto const offsBit4 =
        playback::platform::android::arm64decode::particleEngineTimeOffsets(tbzBit4.data(), tbzBit4.size(), 23u);
    ASSERT_TRUE(offsBit4.has_value());
    EXPECT_EQ(offsBit4->initializedOff, 0xa0);
    EXPECT_EQ(offsBit4->lastTickTimeOff, 0xa8);
}

TEST(AndroidGameAnchorsOfflineTimeTest, RejectsInvalidParticleEngineTickWindows) {
    // Missing prologue `mov x19, x0`.
    auto noThisSave = kParticleEngineTickHead26661;
    noThisSave[13]  = 0xD503201Fu; // nop
    EXPECT_FALSE(
        playback::platform::android::arm64decode::particleEngineTimeOffsets(noThisSave.data(), noThisSave.size(), 23u)
            .has_value()
    );

    // Missing `str x0, [x19, #0xa8]`.
    auto noStore = kParticleEngineTickHead26661;
    noStore[27]  = 0xD503201Fu; // nop
    EXPECT_FALSE(
        playback::platform::android::arm64decode::particleEngineTimeOffsets(noStore.data(), noStore.size(), 23u)
            .has_value()
    );
}

} // namespace
