// The HUD name-tag and container keep-open resolvers decode ARM64 callsites out of
// libminecraftpe.so. These fixtures are real instruction words copied from the 1.26.66.1
// library (RX vaddr equals the file offset), fed directly to the production arm64decode
// matchers so the Android unit-test binary can verify them without a binary fixture.

#include <array>
#include <cstddef>
#include <cstdint>

#include "playback/platform/android/runtime/AndroidGameAnchors.h"

#include "testing/test_framework.h"

namespace {

// LevelRendererPlayer callsite to ActorRenderDispatcher::extractRenderTextObjects,
// file offset 0xb7c47fc..0xb7c483c (1.26.66.1). The `bl` at +0x40 (index 16) is preceded
// within 16 instructions by `add x8, sp, #0x88` (sret) and 8 single-precision `fmov sD, sN`.
constexpr std::array<uint32_t, 17> kExtractRenderTextObjectsCallsite = {
    0xAA1A03E0u, // +0x00 mov x0, x26
    0xD63F0100u, // +0x04 blr x8
    0x1E204004u, // +0x08 fmov s4, s0
    0x1E204025u, // +0x0c fmov s5, s1
    0xF94023E1u, // +0x10 ldr x1, [sp, #0x40]
    0x1E204046u, // +0x14 fmov s6, s2
    0x1E204067u, // +0x18 fmov s7, s3
    0x910223E8u, // +0x1c add x8, sp, #0x88
    0x1E204100u, // +0x20 fmov s0, s8
    0x1E204121u, // +0x24 fmov s1, s9
    0xD101A3A4u, // +0x28 sub x4, x29, #0x68
    0x1E204142u, // +0x2c fmov s2, s10
    0x1E204163u, // +0x30 fmov s3, s11
    0xAA1C03E0u, // +0x34 mov x0, x28
    0xAA1B03E2u, // +0x38 mov x2, x27
    0xAA1A03E3u, // +0x3c mov x3, x26
    0x97CE319Cu, // +0x40 bl ActorRenderDispatcher::extractRenderTextObjects (0xab50eac)
};

// MinecraftScreenController::tick head, file offset 0xa8727c4..0xa872810 (1.26.66.1).
// Saves `this` into x19 at +0x1c, then invokes virtual slot 40 (`#0x140`) at +0x38..+0x44.
constexpr std::array<uint32_t, 20> kMinecraftScreenControllerTickHead = {
    0xD10203FFu, // +0x00 sub sp, sp, #0x80
    0xA9047BFDu, // +0x04 stp x29, x30, [sp, #0x40]
    0xF9002BF7u, // +0x08 str x23, [sp, #0x50]
    0xA90657F6u, // +0x0c stp x22, x21, [sp, #0x60]
    0xA9074FF4u, // +0x10 stp x20, x19, [sp, #0x70]
    0x910103FDu, // +0x14 add x29, sp, #0x40
    0xD53BD056u, // +0x18 mrs x22, tpidr_el0
    0xAA0003F3u, // +0x1c mov x19, x0
    0xF94016C8u, // +0x20 ldr x8, [x22, #0x28]
    0xF81F83A8u, // +0x24 stur x8, [x29, #-8]
    0x3963D008u, // +0x28 ldrb w8, [x0, #0x8f4]
    0x34000128u, // +0x2c cbz w8, +0x24
    0x52800037u, // +0x30 mov w23, #1
    0x3923D27Fu, // +0x34 strb wzr, [x19, #0x8f4]
    0xF9400268u, // +0x38 ldr x8, [x19]
    0xAA1303E0u, // +0x3c mov x0, x19
    0xF940A108u, // +0x40 ldr x8, [x8, #0x140]
    0xD63F0100u, // +0x44 blr x8
    0x37000100u, // +0x48 tbnz w0, #0, +0x20
    0x14000009u, // +0x4c b +0x24
};

TEST(AndroidGameAnchorsHudContainerTest, MatchesExtractRenderTextObjectsCallsite) {
    auto const idx = playback::platform::android::arm64decode::extractRenderTextObjectsCallIndex(
        kExtractRenderTextObjectsCallsite.data(),
        kExtractRenderTextObjectsCallsite.size()
    );
    ASSERT_TRUE(idx.has_value());
    EXPECT_EQ(*idx, 16u);
}

TEST(AndroidGameAnchorsHudContainerTest, RejectsExtractCallsiteWithoutSretOrEnoughFmovs) {
    auto noSret = kExtractRenderTextObjectsCallsite;
    noSret[7]   = 0xD503201Fu; // nop replacing `add x8, sp, #0x88`
    EXPECT_FALSE(
        playback::platform::android::arm64decode::extractRenderTextObjectsCallIndex(noSret.data(), noSret.size())
            .has_value()
    );

    auto tooFewFmovs = kExtractRenderTextObjectsCallsite;
    tooFewFmovs[2]   = 0xD503201Fu;
    tooFewFmovs[3]   = 0xD503201Fu;
    tooFewFmovs[5]   = 0xD503201Fu;
    EXPECT_FALSE(
        playback::platform::android::arm64decode::extractRenderTextObjectsCallIndex(
            tooFewFmovs.data(),
            tooFewFmovs.size()
        )
            .has_value()
    );
}

TEST(AndroidGameAnchorsHudContainerTest, DecodesContainerIsStillValidSlotFromTick) {
    auto const slot = playback::platform::android::arm64decode::firstSelfVirtualCallSlot(
        kMinecraftScreenControllerTickHead.data(),
        kMinecraftScreenControllerTickHead.size(),
        0u,
        80u
    );
    ASSERT_TRUE(slot.has_value());
    EXPECT_EQ(*slot, 40);
}

TEST(AndroidGameAnchorsHudContainerTest, RejectsOutOfBoundsOrMemberVirtualCall) {
    // Rejects when slot >= maxSlotExclusive.
    EXPECT_FALSE(
        playback::platform::android::arm64decode::firstSelfVirtualCallSlot(
            kMinecraftScreenControllerTickHead.data(),
            kMinecraftScreenControllerTickHead.size(),
            0u,
            40u
        )
            .has_value()
    );

    // Rejects a virtual call on a member pointer (`ldr x8, [x19, #0x20]` instead of `[x19, #0]`).
    auto memberCall = kMinecraftScreenControllerTickHead;
    memberCall[14]  = 0xF9401268u; // ldr x8, [x19, #0x20]
    EXPECT_FALSE(
        playback::platform::android::arm64decode::firstSelfVirtualCallSlot(
            memberCall.data(),
            memberCall.size(),
            0u,
            80u
        )
            .has_value()
    );
}

} // namespace
