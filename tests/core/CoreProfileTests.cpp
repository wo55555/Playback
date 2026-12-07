#include "playback/profiles/ActiveProfile.h"
#include "playback/profiles/ProfileBase.h"
#include "playback/profiles/TargetProfile.h"

#include <array>
#include <cstdlib>
#include <iostream>
#include <string_view>

static_assert(playback::profiles::kActiveProfile.mcCode >= 2610);
static_assert(!playback::profiles::kActiveProfile.hasSymbol("nonexistent.symbol"));
static_assert(!playback::profiles::kActiveProfile.hasSignature("nonexistent.signature"));
static_assert(!playback::profiles::kActiveProfile.hasField("nonexistent.field"));

namespace {

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2610_INCLUDED
inline constexpr playback::profiles::TargetProfile const& kAndroid2610Profile = playback::profiles::kActiveProfile;
#else
namespace android_2610_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2610_test::playback::profiles
namespace android_2610_test {
#include "playback/profiles/targets/android_arm64_2610.h"
}
inline constexpr playback::profiles::TargetProfile const& kAndroid2610Profile =
    android_2610_test::playback::profiles::detail::kTargetProfile;
#endif

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2620_INCLUDED
inline constexpr playback::profiles::TargetProfile const& kAndroid2620Profile = playback::profiles::kActiveProfile;
#else
namespace android_2620_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2620_test::playback::profiles
namespace android_2620_test {
#include "playback/profiles/targets/android_arm64_2620.h"
}
inline constexpr playback::profiles::TargetProfile const& kAndroid2620Profile =
    android_2620_test::playback::profiles::detail::kTargetProfile;
#endif

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2630_INCLUDED
inline constexpr playback::profiles::TargetProfile const& kAndroid2630Profile = playback::profiles::kActiveProfile;
#else
namespace android_2630_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2630_test::playback::profiles
namespace android_2630_test {
#include "playback/profiles/targets/android_arm64_2630.h"
}
inline constexpr playback::profiles::TargetProfile const& kAndroid2630Profile =
    android_2630_test::playback::profiles::detail::kTargetProfile;
#endif

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2640_INCLUDED
inline constexpr playback::profiles::TargetProfile const& kAndroid2640Profile = playback::profiles::kActiveProfile;
#else
namespace android_2640_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2640_test::playback::profiles
namespace android_2640_test {
#include "playback/profiles/targets/android_arm64_2640.h"
}
inline constexpr playback::profiles::TargetProfile const& kAndroid2640Profile =
    android_2640_test::playback::profiles::detail::kTargetProfile;
#endif

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2650_INCLUDED
inline constexpr playback::profiles::TargetProfile const& kAndroid2650Profile = playback::profiles::kActiveProfile;
#else
namespace android_2650_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2650_test::playback::profiles
namespace android_2650_test {
#include "playback/profiles/targets/android_arm64_2650.h"
}
inline constexpr playback::profiles::TargetProfile const& kAndroid2650Profile =
    android_2650_test::playback::profiles::detail::kTargetProfile;
#endif

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2660_INCLUDED
inline constexpr playback::profiles::TargetProfile const& kAndroid2660Profile = playback::profiles::kActiveProfile;
#else
namespace android_2660_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2660_test::playback::profiles
namespace android_2660_test {
#include "playback/profiles/targets/android_arm64_2660.h"
}
inline constexpr playback::profiles::TargetProfile const& kAndroid2660Profile =
    android_2660_test::playback::profiles::detail::kTargetProfile;
#endif

struct AndroidProfileExpectation {
    std::string_view targetId;
    std::string_view mcVersion;
    int              mcCode;
    std::string_view expectedBuildLabel;
    std::size_t      ciMinecraftGame;
    std::size_t      ciMinecraft;
    std::size_t      ciLevelRenderer;
    std::size_t      ciCameraEntity;
    std::size_t      ciCameraTargetEntity;
    std::size_t      ciOptions;
    std::size_t      mcSimTimer;
    std::size_t      mcTimerInlined;
    std::size_t      actorStateVector;
    std::size_t      actorRotation;
    std::size_t      lrLevelRendererPlayer;
    std::size_t      lrcCameraPos;
    std::size_t      lrcCameraForward;
    std::size_t      slotCiUpdate;
    std::size_t      slotCiGetLocalPlayer;
    std::size_t      slotCiGetLevel;
    std::size_t      slotCiGetOptions;
    std::size_t      slotCiGetLevelRenderer;
    std::size_t      slotLevelTick;
    std::size_t      slotOptionsSetPerspective;
    std::size_t      slotOptionsGetPerspective;
    std::size_t      slotNecMovePlayer;
    std::size_t      slotNecLevelChunk;
    std::size_t      slotSceneStackTopScreen;
};

[[nodiscard]] constexpr bool checkField(
    playback::profiles::TargetProfile const& profile,
    std::string_view                         key,
    std::size_t                              expectedOffset
) noexcept {
    auto const* binding = profile.findField(key);
    return binding != nullptr && binding->offset == expectedOffset;
}

[[nodiscard]] constexpr bool verifyAndroidProfile(
    playback::profiles::TargetProfile const& profile,
    AndroidProfileExpectation const&         expected
) noexcept {
    return profile.targetId == expected.targetId && profile.osName == "android" && profile.archName == "arm64"
        && profile.mcVersion == expected.mcVersion && profile.mcCode == expected.mcCode
        && profile.fmodLibraryName == "libfmod.so"
        && profile.fingerprint.expectedBuildLabel == expected.expectedBuildLabel
        && profile.fingerprint.elfBuildIdHex.empty() && profile.symbols.empty() && profile.signatures.empty()
        && profile.fields.size() == 24 && checkField(profile, "android.ci.m_minecraft_game", expected.ciMinecraftGame)
        && checkField(profile, "android.ci.m_minecraft", expected.ciMinecraft)
        && checkField(profile, "android.ci.m_level_renderer", expected.ciLevelRenderer)
        && checkField(profile, "android.ci.m_camera_entity", expected.ciCameraEntity)
        && checkField(profile, "android.ci.m_camera_target_entity", expected.ciCameraTargetEntity)
        && checkField(profile, "android.ci.m_options", expected.ciOptions)
        && checkField(profile, "android.mc.m_sim_timer", expected.mcSimTimer)
        && checkField(profile, "android.mc.timer_inlined", expected.mcTimerInlined)
        && checkField(profile, "android.actor.m_state_vector", expected.actorStateVector)
        && checkField(profile, "android.actor.m_rotation", expected.actorRotation)
        && checkField(profile, "android.lr.m_level_renderer_player", expected.lrLevelRendererPlayer)
        && checkField(profile, "android.lrc.m_camera_pos", expected.lrcCameraPos)
        && checkField(profile, "android.lrc.m_camera_forward", expected.lrcCameraForward)
        && checkField(profile, "android.slot.ci_update", expected.slotCiUpdate)
        && checkField(profile, "android.slot.ci_get_local_player", expected.slotCiGetLocalPlayer)
        && checkField(profile, "android.slot.ci_get_level", expected.slotCiGetLevel)
        && checkField(profile, "android.slot.ci_get_options", expected.slotCiGetOptions)
        && checkField(profile, "android.slot.ci_get_level_renderer", expected.slotCiGetLevelRenderer)
        && checkField(profile, "android.slot.level_tick", expected.slotLevelTick)
        && checkField(profile, "android.slot.options_set_perspective", expected.slotOptionsSetPerspective)
        && checkField(profile, "android.slot.options_get_perspective", expected.slotOptionsGetPerspective)
        && checkField(profile, "android.slot.nec_move_player", expected.slotNecMovePlayer)
        && checkField(profile, "android.slot.nec_level_chunk", expected.slotNecLevelChunk)
        && checkField(profile, "android.slot.scenestack_top_screen", expected.slotSceneStackTopScreen);
}

inline constexpr AndroidProfileExpectation kExpect2610{
    "android-arm64-26.10",
    "26.10",
    2610,
    "android-arm64-26.1x",
    0x178u,
    0x180u,
    0x190u,
    0x2e0u,
    0x308u,
    0xb38u,
    0xc8u,
    1u,
    0x208u,
    0x218u,
    0x400u,
    0x6ccu,
    0x6d8u,
    25u,
    32u,
    171u,
    176u,
    188u,
    117u,
    124u,
    125u,
    45u,
    89u,
    40u,
};
inline constexpr AndroidProfileExpectation kExpect2620{
    "android-arm64-26.20",
    "26.20",
    2620,
    "android-arm64-26.2x",
    0x178u,
    0x180u,
    0x190u,
    0x2e0u,
    0x308u,
    0xb68u,
    0xc8u,
    1u,
    0x208u,
    0x218u,
    0x430u,
    0x6ccu,
    0x6d8u,
    25u,
    32u,
    171u,
    176u,
    188u,
    118u,
    126u,
    127u,
    45u,
    89u,
    40u,
};
inline constexpr AndroidProfileExpectation kExpect2630{
    "android-arm64-26.30",
    "26.30",
    2630,
    "android-arm64-26.3x",
    0x178u,
    0x180u,
    0x190u,
    0x2e0u,
    0x308u,
    0xb98u,
    0xc8u,
    1u,
    0x208u,
    0x218u,
    0x430u,
    0x61cu,
    0x628u,
    25u,
    32u,
    171u,
    176u,
    189u,
    118u,
    121u,
    122u,
    47u,
    91u,
    40u,
};
inline constexpr AndroidProfileExpectation kExpect2640{
    "android-arm64-26.40",
    "26.40",
    2640,
    "android-arm64-26.4x",
    0x178u,
    0x180u,
    0x190u,
    0x2e0u,
    0x308u,
    0xc80u,
    0xd0u,
    0u,
    0x208u,
    0x218u,
    0x420u,
    0x61cu,
    0x628u,
    25u,
    32u,
    168u,
    174u,
    187u,
    120u,
    119u,
    120u,
    47u,
    91u,
    40u,
};
inline constexpr AndroidProfileExpectation kExpect2650{
    "android-arm64-26.50",
    "26.50",
    2650,
    "android-arm64-26.5x",
    0x188u,
    0x190u,
    0x1a0u,
    0x2f0u,
    0x318u,
    0xd08u,
    0xd8u,
    0u,
    0x208u,
    0x218u,
    0x420u,
    0x61cu,
    0x628u,
    25u,
    32u,
    169u,
    175u,
    188u,
    120u,
    120u,
    121u,
    47u,
    91u,
    45u,
};
inline constexpr AndroidProfileExpectation kExpect2660{
    "android-arm64-26.60",
    "26.60",
    2660,
    "android-arm64-26.6x",
    0x1a0u,
    0x1a8u,
    0x1b8u,
    0x310u,
    0x338u,
    0xd08u,
    0xe0u,
    0u,
    0x228u,
    0x238u,
    0x430u,
    0x614u,
    0x620u,
    24u,
    31u,
    167u,
    173u,
    186u,
    120u,
    120u,
    121u,
    47u,
    91u,
    45u,
};

static_assert(verifyAndroidProfile(kAndroid2610Profile, kExpect2610));
static_assert(verifyAndroidProfile(kAndroid2620Profile, kExpect2620));
static_assert(verifyAndroidProfile(kAndroid2630Profile, kExpect2630));
static_assert(verifyAndroidProfile(kAndroid2640Profile, kExpect2640));
static_assert(verifyAndroidProfile(kAndroid2650Profile, kExpect2650));
static_assert(verifyAndroidProfile(kAndroid2660Profile, kExpect2660));

} // namespace

#define PROFILE_CHECK(cond)                                                                                            \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " condition failed: " #cond << "\n";              \
            std::exit(EXIT_FAILURE);                                                                                   \
        }                                                                                                              \
    } while (false)

void runCoreProfileTests() {
    auto const& profile = playback::profiles::activeTargetProfile();
    PROFILE_CHECK(&profile == &playback::profiles::kActiveProfile);
    PROFILE_CHECK(!profile.targetId.empty());
    PROFILE_CHECK(profile.targetId == PLAYBACK_TARGET_ID);
    PROFILE_CHECK(profile.mcVersion == PLAYBACK_MC_VERSION);
    PROFILE_CHECK(profile.mcCode >= 2610);
    PROFILE_CHECK(!profile.osName.empty());
    PROFILE_CHECK(!profile.archName.empty());
    PROFILE_CHECK(!profile.fmodLibraryName.empty());
    PROFILE_CHECK(profile.findSymbol("nonexistent.symbol") == nullptr);
    PROFILE_CHECK(profile.findSignature("nonexistent.signature") == nullptr);
    PROFILE_CHECK(profile.findField("nonexistent.field") == nullptr);

    PROFILE_CHECK(verifyAndroidProfile(kAndroid2610Profile, kExpect2610));
    PROFILE_CHECK(verifyAndroidProfile(kAndroid2620Profile, kExpect2620));
    PROFILE_CHECK(verifyAndroidProfile(kAndroid2630Profile, kExpect2630));
    PROFILE_CHECK(verifyAndroidProfile(kAndroid2640Profile, kExpect2640));
    PROFILE_CHECK(verifyAndroidProfile(kAndroid2650Profile, kExpect2650));
    PROFILE_CHECK(verifyAndroidProfile(kAndroid2660Profile, kExpect2660));
}
