#include "playback/core/ui/CompactPreviewModels.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/GestureRecognizer.h"
#include "playback/core/ui/HostTypes.h"
#include "playback/core/ui/InputModeTracker.h"
#include "playback/core/ui/PointerOwnership.h"
#include "playback/core/ui/TouchDisambiguator.h"
#include "playback/core/ui/UiMetrics.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/i18n/I18n.h"
#include "playback/utils/PathUtf8.h"
#include "playback/editor/input/EditorInputState.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/profiles/ProfileBase.h"
#include "playback/profiles/TargetProfile.h"
#include "testing/test_framework.h"

namespace playback::core::ui {
namespace {

using playback::i18n::literals::operator""_tr;

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2610_INCLUDED
namespace a2610 = playback::profiles::detail;
#else
namespace android_2610_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2610_test::playback::profiles
namespace android_2610_test {
#include "playback/profiles/targets/android_arm64_2610.h"
}
namespace a2610 = android_2610_test::playback::profiles::detail;
#endif

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2620_INCLUDED
namespace a2620 = playback::profiles::detail;
#else
namespace android_2620_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2620_test::playback::profiles
namespace android_2620_test {
#include "playback/profiles/targets/android_arm64_2620.h"
}
namespace a2620 = android_2620_test::playback::profiles::detail;
#endif

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2630_INCLUDED
namespace a2630 = playback::profiles::detail;
#else
namespace android_2630_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2630_test::playback::profiles
namespace android_2630_test {
#include "playback/profiles/targets/android_arm64_2630.h"
}
namespace a2630 = android_2630_test::playback::profiles::detail;
#endif

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2640_INCLUDED
namespace a2640 = playback::profiles::detail;
#else
namespace android_2640_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2640_test::playback::profiles
namespace android_2640_test {
#include "playback/profiles/targets/android_arm64_2640.h"
}
namespace a2640 = android_2640_test::playback::profiles::detail;
#endif

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2650_INCLUDED
namespace a2650 = playback::profiles::detail;
#else
namespace android_2650_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2650_test::playback::profiles
namespace android_2650_test {
#include "playback/profiles/targets/android_arm64_2650.h"
}
namespace a2650 = android_2650_test::playback::profiles::detail;
#endif

#ifdef PLAYBACK_PROFILE_ANDROID_ARM64_2660_INCLUDED
namespace a2660 = playback::profiles::detail;
#else
namespace android_2660_test::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace android_2660_test::playback::profiles
namespace android_2660_test {
#include "playback/profiles/targets/android_arm64_2660.h"
}
namespace a2660 = android_2660_test::playback::profiles::detail;
#endif

struct AndroidProfileFixture {
    playback::profiles::TargetProfile const&          runtime;
    std::span<playback::profiles::FieldBinding const> baseline;
};

constexpr AndroidProfileFixture kAndroid2610Profile{
    a2610::kTargetProfile,
    a2610::offline_baseline::kOfflineBaselineFields
};
constexpr AndroidProfileFixture kAndroid2620Profile{
    a2620::kTargetProfile,
    a2620::offline_baseline::kOfflineBaselineFields
};
constexpr AndroidProfileFixture kAndroid2630Profile{
    a2630::kTargetProfile,
    a2630::offline_baseline::kOfflineBaselineFields
};
constexpr AndroidProfileFixture kAndroid2640Profile{
    a2640::kTargetProfile,
    a2640::offline_baseline::kOfflineBaselineFields
};
constexpr AndroidProfileFixture kAndroid2650Profile{
    a2650::kTargetProfile,
    a2650::offline_baseline::kOfflineBaselineFields
};
constexpr AndroidProfileFixture kAndroid2660Profile{
    a2660::kTargetProfile,
    a2660::offline_baseline::kOfflineBaselineFields
};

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

[[nodiscard]] constexpr bool
checkField(AndroidProfileFixture const& profile, std::string_view key, std::size_t expectedOffset) noexcept {
    for (auto const& binding : profile.baseline) {
        if (binding.key == key) return binding.offset == expectedOffset;
    }
    return false;
}

[[nodiscard]] constexpr bool
verifyAndroidProfile(AndroidProfileFixture const& profile, AndroidProfileExpectation const& expected) noexcept {
    auto const& runtime = profile.runtime;
    return runtime.targetId == expected.targetId && runtime.osName == "android" && runtime.archName == "arm64"
        && runtime.mcVersion == expected.mcVersion && runtime.mcCode == expected.mcCode
        && runtime.fmodLibraryName == "libfmod.so"
        && runtime.fingerprint.expectedBuildLabel == expected.expectedBuildLabel
        && runtime.fingerprint.elfBuildIdHex.empty() && runtime.symbols.empty() && runtime.signatures.empty()
        && runtime.fields.empty() && profile.baseline.size() == 24
        && checkField(profile, "android.ci.m_minecraft_game", expected.ciMinecraftGame)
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

static_assert(playback::profiles::kActiveProfile.mcCode >= 2610);
static_assert(!playback::profiles::kActiveProfile.hasSymbol("nonexistent.symbol"));
static_assert(!playback::profiles::kActiveProfile.hasSignature("nonexistent.signature"));
static_assert(!playback::profiles::kActiveProfile.hasField("nonexistent.field"));
static_assert(verifyAndroidProfile(kAndroid2610Profile, kExpect2610));
static_assert(verifyAndroidProfile(kAndroid2620Profile, kExpect2620));
static_assert(verifyAndroidProfile(kAndroid2630Profile, kExpect2630));
static_assert(verifyAndroidProfile(kAndroid2640Profile, kExpect2640));
static_assert(verifyAndroidProfile(kAndroid2650Profile, kExpect2650));
static_assert(verifyAndroidProfile(kAndroid2660Profile, kExpect2660));

TEST(TouchAndInputCoreTest, DisambiguatesTapScrollHoldDragAndLongPress) {
    TouchDisambiguator td;
    EXPECT_EQ(td.state(), TouchDisambiguationState::Idle);

    // Quick tap (< 8dp, up at 60ms).
    EXPECT_EQ(td.onDown(100.0f, 100.0f, 1000, true), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.state(), TouchDisambiguationState::Pending);
    EXPECT_EQ(td.onMove(104.0f, 103.0f, 1040, 1.0f), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.onUp(1060), TouchDisambiguationEvent::Tap);
    EXPECT_EQ(td.state(), TouchDisambiguationState::Idle);

    // Tap held past kHoldDragMs (140ms) but lifted before kLongPressMs (400ms) without exceeding slop -> Tap.
    EXPECT_EQ(td.onDown(50.0f, 50.0f, 2000, true), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.update(2200), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.state(), TouchDisambiguationState::Pending);
    EXPECT_EQ(td.onUp(2250), TouchDisambiguationEvent::Tap);
    EXPECT_EQ(td.state(), TouchDisambiguationState::Idle);

    // Quick swipe in scrollable region (< 140ms, > 8dp) -> ScrollBegin / ScrollMove / Ended.
    EXPECT_EQ(td.onDown(100.0f, 100.0f, 3000, true), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.onMove(112.0f, 100.0f, 3050, 1.0f), TouchDisambiguationEvent::ScrollBegin);
    EXPECT_EQ(td.state(), TouchDisambiguationState::Scrolling);
    EXPECT_EQ(td.onMove(130.0f, 102.0f, 3080, 1.0f), TouchDisambiguationEvent::ScrollMove);
    EXPECT_NEAR(td.deltaX(), 18.0f, 1e-2f);
    EXPECT_NEAR(td.totalDeltaX(), 30.0f, 1e-2f);
    EXPECT_EQ(td.onUp(3100), TouchDisambiguationEvent::Ended);
    EXPECT_EQ(td.state(), TouchDisambiguationState::Idle);

    // Quick drag outside scrollable region -> HoldDragBegin immediately after slop.
    EXPECT_EQ(td.onDown(100.0f, 100.0f, 4000, false), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.onMove(115.0f, 100.0f, 4040, 1.0f), TouchDisambiguationEvent::HoldDragBegin);
    EXPECT_EQ(td.state(), TouchDisambiguationState::HoldDragging);
    EXPECT_EQ(td.onMove(125.0f, 105.0f, 4070, 1.0f), TouchDisambiguationEvent::HoldDragMove);
    EXPECT_EQ(td.onUp(4100), TouchDisambiguationEvent::Ended);
    EXPECT_EQ(td.state(), TouchDisambiguationState::Idle);

    // Hold >= 140ms in scrollable region, then move > 8dp -> HoldDragBegin.
    EXPECT_EQ(td.onDown(200.0f, 200.0f, 5000, true), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.update(5140), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.onMove(215.0f, 200.0f, 5180, 1.0f), TouchDisambiguationEvent::HoldDragBegin);
    EXPECT_EQ(td.state(), TouchDisambiguationState::HoldDragging);
    EXPECT_EQ(td.onMove(230.0f, 200.0f, 5210, 1.0f), TouchDisambiguationEvent::HoldDragMove);
    EXPECT_EQ(td.onUp(5250), TouchDisambiguationEvent::Ended);

    // Long press at 400ms within slop (dpiScale=3.0 -> 24px slop).
    EXPECT_EQ(td.onDown(300.0f, 300.0f, 6000, true), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.onMove(320.0f, 300.0f, 6100, 3.0f), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.update(6399), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.update(6400), TouchDisambiguationEvent::LongPress);
    EXPECT_EQ(td.state(), TouchDisambiguationState::LongPressed);
    EXPECT_EQ(td.update(6500), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.onMove(360.0f, 300.0f, 6520, 3.0f), TouchDisambiguationEvent::None);
    EXPECT_EQ(td.onUp(6600), TouchDisambiguationEvent::Ended);
    EXPECT_EQ(td.state(), TouchDisambiguationState::Idle);

    // Reset clears active state.
    (void)td.onDown(10.0f, 10.0f, 7000, true);
    td.reset();
    EXPECT_EQ(td.state(), TouchDisambiguationState::Idle);
    EXPECT_EQ(td.onUp(7050), TouchDisambiguationEvent::None);
}

TEST(TouchAndInputCoreTest, RecognizesLongPressPinchAndTwoFingerPanGestures) {
    GestureRecognizer gr;
    EXPECT_EQ(gr.activeTouchCount(), 0u);

    // Single touch long press fires once at 400ms within slop.
    gr.onTouchDown(1, 100.0f, 100.0f, 1000);
    EXPECT_EQ(gr.activeTouchCount(), 1u);
    gr.onTouchMove(1, 104.0f, 104.0f, 1200);
    auto const beforeLong = gr.endFrame(1399, 1.0f);
    EXPECT_FALSE(beforeLong.longPressTriggered);

    auto const atLong = gr.endFrame(1400, 1.0f);
    EXPECT_TRUE(atLong.longPressTriggered);
    EXPECT_NEAR(atLong.longPressX, 104.0f, 1e-2f);
    EXPECT_NEAR(atLong.longPressY, 104.0f, 1e-2f);

    auto const afterLong = gr.endFrame(1500, 1.0f);
    EXPECT_FALSE(afterLong.longPressTriggered);
    gr.onTouchUp(1, 1550);
    EXPECT_EQ(gr.activeTouchCount(), 0u);

    // Slop exceeded cancels long press.
    gr.onTouchDown(1, 100.0f, 100.0f, 2000);
    gr.onTouchMove(1, 120.0f, 100.0f, 2100);
    EXPECT_FALSE(gr.endFrame(2500, 1.0f).longPressTriggered);
    gr.onTouchUp(1, 2550);

    // Two-finger pinch + pan accumulates per frame and suppresses single pointer until all lift.
    gr.onTouchDown(10, 100.0f, 100.0f, 3000);
    gr.onTouchDown(11, 200.0f, 100.0f, 3010);
    EXPECT_EQ(gr.activeTouchCount(), 2u);
    gr.onTouchMove(10, 60.0f, 120.0f, 3020);
    gr.onTouchMove(11, 260.0f, 120.0f, 3020);

    auto const multi = gr.endFrame(3030, 1.0f);
    EXPECT_TRUE(multi.pinchActive);
    EXPECT_TRUE(multi.twoFingerPanActive);
    EXPECT_TRUE(multi.suppressSinglePointer);
    EXPECT_NEAR(multi.pinchScaleDelta, 2.0f, 1e-2f);
    EXPECT_NEAR(multi.panDeltaX, 10.0f, 1e-2f);
    EXPECT_NEAR(multi.panDeltaY, 20.0f, 1e-2f);

    // Next idle frame resets frame deltas.
    auto const idleMulti = gr.endFrame(3050, 1.0f);
    EXPECT_TRUE(idleMulti.pinchActive);
    EXPECT_NEAR(idleMulti.pinchScaleDelta, 1.0f, 1e-4f);
    EXPECT_NEAR(idleMulti.panDeltaX, 0.0f, 1e-4f);

    // Lifting one finger keeps suppressSinglePointer active until the last finger lifts.
    gr.onTouchUp(10, 3060);
    EXPECT_TRUE(gr.endFrame(3070, 1.0f).suppressSinglePointer);
    gr.onTouchUp(11, 3080);
    EXPECT_FALSE(gr.endFrame(3090, 1.0f).suppressSinglePointer);

    gr.onTouchDown(12, 10.0f, 10.0f, 4000);
    gr.onTouchCancel();
    EXPECT_EQ(gr.activeTouchCount(), 0u);
}

TEST(TouchAndInputCoreTest, EvaluatesViewportLongPressForConsumedAndPassthroughTouches) {
    GestureOutput consumed{};
    consumed.longPressTriggered = true;
    consumed.longPressX         = 200.0f;
    consumed.longPressY         = 150.0f;

    EXPECT_TRUE(shouldTriggerViewportLongPress(consumed, true, false, false, 100.0f, 100.0f, 400.0f, 300.0f));
    EXPECT_FALSE(shouldTriggerViewportLongPress(consumed, false, false, false, 100.0f, 100.0f, 400.0f, 300.0f));

    GestureOutput passthrough{};
    passthrough.longPressTriggered   = true;
    passthrough.longPressPassthrough = true;
    passthrough.longPressX           = 200.0f;
    passthrough.longPressY           = 150.0f;

    EXPECT_TRUE(shouldTriggerViewportLongPress(passthrough, false, true, false, 100.0f, 100.0f, 400.0f, 300.0f));
    EXPECT_FALSE(shouldTriggerViewportLongPress(passthrough, false, true, true, 100.0f, 100.0f, 400.0f, 300.0f));
    EXPECT_FALSE(shouldTriggerViewportLongPress(passthrough, false, true, false, 250.0f, 100.0f, 400.0f, 300.0f));
    EXPECT_FALSE(shouldTriggerViewportLongPress(passthrough, false, false, false, 100.0f, 100.0f, 400.0f, 300.0f));
}

TEST(TouchAndInputCoreTest, TracksOrthogonalInputCapabilitiesAndSimulatedOverrides) {

    InputModeTracker tracker(InputMode::Touch);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, false, false}));
    EXPECT_EQ(tracker.activeMode(), InputMode::Touch);

    tracker.onKeyboardKey(100);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, true, false}));
    EXPECT_EQ(tracker.activeMode(), InputMode::Touch);

    // Pointer move below deadzone does not flip primaryPointer.
    tracker.onPointerMove(2.0f, 2.0f, 200);
    EXPECT_EQ(tracker.capabilities().primaryPointer, PrimaryPointer::Touch);

    // Touch reinforces current pointer; mouse move within debounce window is ignored.
    tracker.onTouchEvent(200);
    tracker.onPointerMove(4.0f, 0.0f, 300);
    EXPECT_EQ(tracker.capabilities().primaryPointer, PrimaryPointer::Touch);

    // Mouse move >= deadzone after debounce flips primaryPointer to Mouse and keeps hasKeyboard.
    tracker.onPointerMove(4.0f, 0.0f, 500);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Mouse, true, false}));
    EXPECT_EQ(tracker.activeMode(), InputMode::MouseKeyboard);

    // Touch after debounce flips primaryPointer back to Touch while preserving hasKeyboard.
    tracker.onTouchEvent(800);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, true, false}));
    EXPECT_EQ(tracker.activeMode(), InputMode::Touch);

    tracker.onGamepadInput(900);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, true, true}));
    tracker.setHasKeyboard(false);
    tracker.setHasGamepad(false);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, false, false}));

    tracker.syncEngineInputMode(InputMode::Gamepad, 950);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, false, true}));
    tracker.syncEngineInputMode(InputMode::MouseKeyboard, 1100);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Mouse, false, true}));

    // Simulated mode overrides capabilities() while preserving detectedCapabilities().
    tracker.setSimulatedInputMode(InputMode::Touch);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, false, false}));
    EXPECT_TRUE((tracker.detectedCapabilities() == InputCapabilities{PrimaryPointer::Mouse, false, true}));
    tracker.setSimulatedInputMode(InputMode::Gamepad);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, false, true}));
    tracker.setSimulatedInputMode(InputMode::MouseKeyboard);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Mouse, true, false}));
    tracker.setSimulatedInputMode(std::nullopt);
    EXPECT_TRUE((tracker.capabilities() == InputCapabilities{PrimaryPointer::Mouse, false, true}));
}

TEST(TouchAndInputCoreTest, DerivesDisplayAndUiMetricsFromInputCapabilities) {

    {
        DisplayMetrics dm{};
        dm.framebufferWidth  = 800.0f;
        dm.framebufferHeight = 450.0f;
        dm.dpiScale          = 1.0f;
        dm.setInputCapabilities(InputCapabilities{PrimaryPointer::Touch, false, false});
        EXPECT_EQ(dm.activeInput, InputMode::Touch);
        EXPECT_EQ(dm.resolveLayoutClass(), LayoutClass::Compact);
        EXPECT_EQ(dm.resolveProfile(), LayoutProfile::CompactTouch);

        auto const metrics = buildUiMetrics(dm);
        EXPECT_TRUE(metrics.isTouch());
        EXPECT_FALSE(metrics.isMouse());
        EXPECT_EQ(metrics.density, Density::Touch);
        EXPECT_NEAR(metrics.minHitSizePx, 48.0f, 1e-2f);
        EXPECT_NEAR(metrics.rowHeightPx, 48.0f, 1e-2f);
        EXPECT_NEAR(metrics.controlHeightPx, 44.0f, 1e-2f);
        EXPECT_NEAR(metrics.iconRailWidthPx, 56.0f, 1e-2f);
        EXPECT_TRUE(metrics.autoSoftKeyboard);
        EXPECT_FALSE(metrics.showCustomCursor);
        EXPECT_FALSE(metrics.enableHoverTooltips);
        EXPECT_TRUE(metrics.showVirtualJoystick);
    }
    {
        DisplayMetrics dm{};
        dm.framebufferWidth  = 1280.0f;
        dm.framebufferHeight = 800.0f;
        dm.dpiScale          = 1.0f;
        dm.setInputCapabilities(InputCapabilities{PrimaryPointer::Touch, true, false});
        auto const metrics = buildUiMetrics(dm);
        EXPECT_TRUE(metrics.isTouch());
        EXPECT_TRUE(metrics.hasKeyboard);
        EXPECT_FALSE(metrics.autoSoftKeyboard);
        EXPECT_TRUE(metrics.showVirtualJoystick);
    }
    {
        DisplayMetrics dm{};
        dm.framebufferWidth  = 1280.0f;
        dm.framebufferHeight = 800.0f;
        dm.dpiScale          = 1.0f;
        dm.setInputCapabilities(InputCapabilities{PrimaryPointer::Mouse, true, false});
        auto const metrics = buildUiMetrics(dm);
        EXPECT_TRUE(metrics.isMouse());
        EXPECT_NEAR(metrics.minHitSizePx, 26.0f, 1e-2f);
        EXPECT_TRUE(metrics.showCustomCursor);
        EXPECT_TRUE(metrics.enableHoverTooltips);
        EXPECT_FALSE(metrics.autoSoftKeyboard);
        EXPECT_FALSE(metrics.showVirtualJoystick);
    }
}

TEST(TouchAndInputCoreTest, EvaluatesCameraBasisMathAndFreeCameraSteps) {
    // FreeCameraPose steps across cardinal yaw angles and pitch/yaw clamping.
    auto const p0 = camera::applyFreeCameraStep(
        camera::FreeCameraPose{0.0f, 10.0f, 0.0f, 0.0f, 0.0f},
        2.0f,
        3.0f,
        1.5f,
        0.0f,
        0.0f
    );
    EXPECT_NEAR(p0.x, -3.0f, 1e-3f);
    EXPECT_NEAR(p0.y, 11.5f, 1e-3f);
    EXPECT_NEAR(p0.z, 2.0f, 1e-3f);

    auto const p90 = camera::applyFreeCameraStep(
        camera::FreeCameraPose{0.0f, 0.0f, 0.0f, 90.0f, 0.0f},
        2.0f,
        3.0f,
        0.0f,
        0.0f,
        0.0f
    );
    EXPECT_NEAR(p90.x, -2.0f, 1e-3f);
    EXPECT_NEAR(p90.z, -3.0f, 1e-3f);

    auto const p180 = camera::applyFreeCameraStep(
        camera::FreeCameraPose{0.0f, 0.0f, 0.0f, 180.0f, 0.0f},
        2.0f,
        3.0f,
        0.0f,
        0.0f,
        0.0f
    );
    EXPECT_NEAR(p180.x, 3.0f, 1e-3f);
    EXPECT_NEAR(p180.z, -2.0f, 1e-3f);

    auto const pNeg90 = camera::applyFreeCameraStep(
        camera::FreeCameraPose{0.0f, 0.0f, 0.0f, -90.0f, 0.0f},
        2.0f,
        3.0f,
        0.0f,
        0.0f,
        0.0f
    );
    EXPECT_NEAR(pNeg90.x, 2.0f, 1e-3f);
    EXPECT_NEAR(pNeg90.z, 3.0f, 1e-3f);

    auto const clamped = camera::applyFreeCameraStep(
        camera::FreeCameraPose{0.0f, 0.0f, 0.0f, 170.0f, 80.0f},
        0.0f,
        0.0f,
        0.0f,
        20.0f,
        50.0f
    );
    EXPECT_NEAR(clamped.yawDeg, -170.0f, 1e-3f);
    EXPECT_NEAR(clamped.pitchDeg, 89.0f, 1e-3f);

    auto const clampedLow = camera::applyFreeCameraStep(
        camera::FreeCameraPose{0.0f, 0.0f, 0.0f, -170.0f, -80.0f},
        0.0f,
        0.0f,
        0.0f,
        -20.0f,
        -50.0f
    );
    EXPECT_NEAR(clampedLow.yawDeg, 170.0f, 1e-3f);
    EXPECT_NEAR(clampedLow.pitchDeg, -89.0f, 1e-3f);

    EXPECT_NEAR(std::fabs(camera::wrapDegrees180(540.0f)), 180.0f, 1e-3f);
    EXPECT_NEAR(camera::wrapDegrees180(-360.0f), 0.0f, 1e-3f);

    // CameraBasis + viewMatrix orthonormality and finite checks.
    playback::keyframe::CameraRenderState state{};
    state.x   = 10.0f;
    state.y   = 70.0f;
    state.z   = -20.0f;
    state.fov = 70.0f;
    EXPECT_TRUE(camera::isFiniteCameraState(state));

    auto const b0 = camera::basisFromState(state);
    EXPECT_NEAR(b0.forward.z, 1.0f, 1e-4f);
    EXPECT_NEAR(b0.right.x, -1.0f, 1e-4f);
    EXPECT_NEAR(b0.up.y, 1.0f, 1e-4f);

    state.yaw         = 35.0f;
    state.pitch       = 45.0f;
    state.roll        = 30.0f;
    auto const bCombo = camera::basisFromState(state);
    EXPECT_NEAR(camera::dotVec3(bCombo.right, bCombo.right), 1.0f, 1e-4f);
    EXPECT_NEAR(camera::dotVec3(bCombo.up, bCombo.up), 1.0f, 1e-4f);
    EXPECT_NEAR(camera::dotVec3(bCombo.forward, bCombo.forward), 1.0f, 1e-4f);
    EXPECT_NEAR(camera::dotVec3(bCombo.right, bCombo.up), 0.0f, 1e-4f);
    EXPECT_NEAR(camera::dotVec3(bCombo.right, bCombo.forward), 0.0f, 1e-4f);
    EXPECT_NEAR(camera::dotVec3(bCombo.up, bCombo.forward), 0.0f, 1e-4f);

    glm::vec3 const pos{state.x, state.y, state.z};
    auto const      vm   = camera::viewMatrix(pos, bCombo);
    glm::vec4 const eyeV = vm * glm::vec4{pos.x, pos.y, pos.z, 1.0f};
    EXPECT_NEAR(eyeV.x, 0.0f, 1e-4f);
    EXPECT_NEAR(eyeV.y, 0.0f, 1e-4f);
    EXPECT_NEAR(eyeV.z, 0.0f, 1e-4f);
    EXPECT_NEAR(eyeV.w, 1.0f, 1e-4f);

    auto badFov = state;
    badFov.fov  = 180.0f;
    EXPECT_FALSE(camera::isFiniteCameraState(badFov));
    auto nanState = state;
    nanState.x    = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(camera::isFiniteCameraState(nanState));
    EXPECT_FALSE(camera::isFiniteVec3(glm::vec3{0.0f, std::numeric_limits<float>::infinity(), 0.0f}));
    auto const zeroNorm = camera::normalizeVec3(glm::vec3{0.0f, 0.0f, 0.0f});
    EXPECT_NEAR(zeroNorm.x, 0.0f, 1e-6f);
    EXPECT_NEAR(zeroNorm.y, 0.0f, 1e-6f);
    EXPECT_NEAR(zeroNorm.z, 0.0f, 1e-6f);
}

TEST(TouchAndInputCoreTest, ValidateCameraPitch) {
    float const nan = std::numeric_limits<float>::quiet_NaN();
    float const inf = std::numeric_limits<float>::infinity();

    EXPECT_EQ(camera::validateCameraPitch(-90.0f), -90.0f);
    EXPECT_EQ(camera::validateCameraPitch(90.0f), 90.0f);
    EXPECT_EQ(camera::validateCameraPitch(-91.0f), -90.0f);
    EXPECT_EQ(camera::validateCameraPitch(91.0f), 90.0f);
    EXPECT_FALSE(camera::validateCameraPitch(nan));
    EXPECT_FALSE(camera::validateCameraPitch(inf));
    EXPECT_FALSE(camera::validateCameraPitch(-inf));
}

TEST(TouchAndInputCoreTest, SanitizesCameraPitchFovAndOverridePose) {
    float const nan = std::numeric_limits<float>::quiet_NaN();
    float const inf = std::numeric_limits<float>::infinity();

    // isValidCameraFov: strictly within (1.0f, 179.0f) and finite.
    EXPECT_TRUE(camera::isValidCameraFov(camera::kDefaultCameraFov));
    EXPECT_TRUE(camera::isValidCameraFov(1.01f));
    EXPECT_TRUE(camera::isValidCameraFov(178.99f));
    EXPECT_FALSE(camera::isValidCameraFov(1.0f));
    EXPECT_FALSE(camera::isValidCameraFov(0.0f));
    EXPECT_FALSE(camera::isValidCameraFov(-30.0f));
    EXPECT_FALSE(camera::isValidCameraFov(179.0f));
    EXPECT_FALSE(camera::isValidCameraFov(180.0f));
    EXPECT_FALSE(camera::isValidCameraFov(nan));
    EXPECT_FALSE(camera::isValidCameraFov(inf));
    EXPECT_FALSE(camera::isValidCameraFov(-inf));

    // sanitizeCameraPitch: finite pitch -> finite fallback -> 0.0f, clamped to [-89.9f, 89.9f].
    EXPECT_NEAR(camera::sanitizeCameraPitch(25.5f), 25.5f, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraPitch(120.0f), camera::kMaxCameraPitchDegrees, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraPitch(-120.0f), camera::kMinCameraPitchDegrees, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraPitch(nan, 15.0f), 15.0f, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraPitch(inf, -20.0f), -20.0f, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraPitch(-inf, 95.0f), camera::kMaxCameraPitchDegrees, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraPitch(nan, -95.0f), camera::kMinCameraPitchDegrees, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraPitch(nan, nan), 0.0f, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraPitch(inf, -inf), 0.0f, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraPitch(nan), 0.0f, 1e-5f);

    // sanitizeCameraFov: valid fov -> valid fallback -> kDefaultCameraFov.
    EXPECT_NEAR(camera::sanitizeCameraFov(90.0f), 90.0f, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraFov(1.0f, 60.0f), 60.0f, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraFov(-5.0f, 60.0f), 60.0f, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraFov(179.0f, 85.0f), 85.0f, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraFov(200.0f, 85.0f), 85.0f, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraFov(nan, 55.0f), 55.0f, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraFov(inf, 1.0f), camera::kDefaultCameraFov, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraFov(0.0f, 179.0f), camera::kDefaultCameraFov, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraFov(nan, nan), camera::kDefaultCameraFov, 1e-5f);
    EXPECT_NEAR(camera::sanitizeCameraFov(nan), camera::kDefaultCameraFov, 1e-5f);

    // clampRuntimeCameraFov: non-finite or <= 0 -> nullopt; else clamped to [5.0f, 130.0f].
    EXPECT_FALSE(camera::clampRuntimeCameraFov(0.0f).has_value());
    EXPECT_FALSE(camera::clampRuntimeCameraFov(-10.0f).has_value());
    EXPECT_FALSE(camera::clampRuntimeCameraFov(nan).has_value());
    EXPECT_FALSE(camera::clampRuntimeCameraFov(inf).has_value());
    EXPECT_FALSE(camera::clampRuntimeCameraFov(-inf).has_value());
    auto const clampedLowFov = camera::clampRuntimeCameraFov(2.5f);
    ASSERT_TRUE(clampedLowFov.has_value());
    EXPECT_NEAR(*clampedLowFov, camera::kMinRuntimeCameraFov, 1e-5f);
    auto const clampedHighFov = camera::clampRuntimeCameraFov(155.0f);
    ASSERT_TRUE(clampedHighFov.has_value());
    EXPECT_NEAR(*clampedHighFov, camera::kMaxRuntimeCameraFov, 1e-5f);
    auto const validRuntimeFov = camera::clampRuntimeCameraFov(82.5f);
    ASSERT_TRUE(validRuntimeFov.has_value());
    EXPECT_NEAR(*validRuntimeFov, 82.5f, 1e-5f);

    // sanitizeCameraOverridePose: rejects non-finite x/y/z/yaw/pitch, clamps pitch, falls back bad FOV.
    EXPECT_FALSE(camera::sanitizeCameraOverridePose(nan, 2.0f, 3.0f, 45.0f, 10.0f, 70.0f).has_value());
    EXPECT_FALSE(camera::sanitizeCameraOverridePose(1.0f, inf, 3.0f, 45.0f, 10.0f, 70.0f).has_value());
    EXPECT_FALSE(camera::sanitizeCameraOverridePose(1.0f, 2.0f, -inf, 45.0f, 10.0f, 70.0f).has_value());
    EXPECT_FALSE(camera::sanitizeCameraOverridePose(1.0f, 2.0f, 3.0f, nan, 10.0f, 70.0f).has_value());
    EXPECT_FALSE(camera::sanitizeCameraOverridePose(1.0f, 2.0f, 3.0f, 45.0f, inf, 70.0f).has_value());

    auto const clampedPose = camera::sanitizeCameraOverridePose(1.5f, 64.0f, -8.25f, 135.0f, 110.0f, nan);
    ASSERT_TRUE(clampedPose.has_value());
    EXPECT_NEAR(clampedPose->x, 1.5f, 1e-5f);
    EXPECT_NEAR(clampedPose->y, 64.0f, 1e-5f);
    EXPECT_NEAR(clampedPose->z, -8.25f, 1e-5f);
    EXPECT_NEAR(clampedPose->yaw, 135.0f, 1e-5f);
    EXPECT_NEAR(clampedPose->pitch, camera::kMaxCameraPitchDegrees, 1e-5f);
    EXPECT_NEAR(clampedPose->fov, camera::kDefaultCameraFov, 1e-5f);

    auto const validPose = camera::sanitizeCameraOverridePose(-3.0f, 72.0f, 9.0f, -45.0f, -95.0f, 95.0f);
    ASSERT_TRUE(validPose.has_value());
    EXPECT_NEAR(validPose->x, -3.0f, 1e-5f);
    EXPECT_NEAR(validPose->y, 72.0f, 1e-5f);
    EXPECT_NEAR(validPose->z, 9.0f, 1e-5f);
    EXPECT_NEAR(validPose->yaw, -45.0f, 1e-5f);
    EXPECT_NEAR(validPose->pitch, camera::kMinCameraPitchDegrees, 1e-5f);
    EXPECT_NEAR(validPose->fov, 95.0f, 1e-5f);
}

TEST(TouchAndInputCoreTest, RoundTripsPathUtf8AndInMemoryI18nCatalog) {
    std::string const utf8Name = "replays/中文录像_2026/bgm_测试.mp3";
    auto const        p        = util::utf8ToPath(utf8Name);
    EXPECT_EQ(util::normalizeForwardSlashes(util::pathToUtf8(p)), utf8Name);
    EXPECT_EQ(util::normalizeForwardSlashes("a\\b\\c.wav"), "a/b/c.wav");

    auto& catalog = playback::i18n::Catalog::instance();
    catalog.clear();

    EXPECT_TRUE(catalog.loadLocaleJson(
        "en_US",
        R"({
            "playback": {
                "greeting": "Hello {}!",
                "mixed": "Selected {0} keys and {1} cuts",
                "speed": "{:.2f} fps",
                "onlyEn": "English Fallback",
                "broken": "Bad {format"
            }
        })"
    ));
    EXPECT_TRUE(catalog.loadLocaleJson(
        "zh-CN",
        "\xEF\xBB\xBF"
        R"({
            "playback": {
                "greeting": "你好 {}！",
                "speed": "{:.2f} 帧/秒"
            }
        })"
    ));

    catalog.setActiveLocale("zh_CN.UTF-8");
    EXPECT_EQ(catalog.activeLocale(), "zh_cn");
    EXPECT_EQ("playback.greeting"_tr("Alex"), "你好 Alex！");
    EXPECT_EQ("playback.speed"_tr(59.946), "59.95 帧/秒");
    EXPECT_EQ("playback.onlyEn"_tr(), "English Fallback");
    EXPECT_EQ("playback.mixed"_tr(3, 2), "Selected 3 keys and 2 cuts");
    EXPECT_EQ(catalog.lookup("playback.greeting", "zh_TW"), "你好 {}！");
    EXPECT_EQ("playback.broken"_tr(123), "Bad {format");
    EXPECT_EQ("playback.missing.key"_tr(), "playback.missing.key");

    catalog.clear();
}

TEST(TouchAndInputCoreTest, VerifiesActiveAndAndroidTargetProfileMetadata) {
    auto const& profile = playback::profiles::activeTargetProfile();
    EXPECT_EQ(&profile, &playback::profiles::kActiveProfile);
    EXPECT_FALSE(profile.targetId.empty());
    EXPECT_EQ(profile.targetId, PLAYBACK_TARGET_ID);
    EXPECT_EQ(profile.mcVersion, PLAYBACK_MC_VERSION);
    EXPECT_GE(profile.mcCode, 2610);
    EXPECT_FALSE(profile.osName.empty());
    EXPECT_FALSE(profile.archName.empty());
    EXPECT_FALSE(profile.fmodLibraryName.empty());
    EXPECT_EQ(profile.findSymbol("nonexistent.symbol"), nullptr);
    EXPECT_EQ(profile.findSignature("nonexistent.signature"), nullptr);
    EXPECT_EQ(profile.findField("nonexistent.field"), nullptr);

    EXPECT_TRUE(verifyAndroidProfile(kAndroid2610Profile, kExpect2610));
    EXPECT_TRUE(verifyAndroidProfile(kAndroid2620Profile, kExpect2620));
    EXPECT_TRUE(verifyAndroidProfile(kAndroid2630Profile, kExpect2630));
    EXPECT_TRUE(verifyAndroidProfile(kAndroid2640Profile, kExpect2640));
    EXPECT_TRUE(verifyAndroidProfile(kAndroid2650Profile, kExpect2650));
    EXPECT_TRUE(verifyAndroidProfile(kAndroid2660Profile, kExpect2660));
}

TEST(EditorInputStateTest, TracksVisibilityCaptureAndExportMouseBlocking) {
    struct StateGuard {
        ~StateGuard() {
            (void)playback::exporting::setExportActivityActive(false);
            playback::editor::input::detail::resetVisibilityAtomics();
        }
    } guard;

    (void)playback::exporting::setExportActivityActive(false);
    playback::editor::input::detail::resetVisibilityAtomics();

    EXPECT_FALSE(playback::editor::input::isUiVisible());
    EXPECT_FALSE(playback::editor::input::isGameInputCaptured());
    EXPECT_FALSE(playback::editor::input::isUiKeyboardCaptured());
    EXPECT_TRUE(playback::editor::input::shouldMCBEConsumeMouse());

    playback::editor::input::detail::storeUiVisible(true);
    playback::editor::input::setUiKeyboardCaptured(true);
    EXPECT_TRUE(playback::editor::input::isUiVisible());
    EXPECT_TRUE(playback::editor::input::isUiKeyboardCaptured());
    EXPECT_FALSE(playback::editor::input::shouldMCBEConsumeMouse());

    EXPECT_TRUE(playback::editor::input::detail::exchangeGameInputCaptured(true));
    EXPECT_FALSE(playback::editor::input::detail::exchangeGameInputCaptured(true));
    EXPECT_TRUE(playback::editor::input::isGameInputCaptured());
    EXPECT_TRUE(playback::editor::input::shouldMCBEConsumeMouse());

    (void)playback::exporting::setExportActivityActive(true);
    EXPECT_FALSE(playback::editor::input::shouldMCBEConsumeMouse());
    (void)playback::exporting::setExportActivityActive(false);
    EXPECT_TRUE(playback::editor::input::shouldMCBEConsumeMouse());

    EXPECT_TRUE(playback::editor::input::detail::exchangeGameInputCaptured(false));
    EXPECT_FALSE(playback::editor::input::isGameInputCaptured());
    EXPECT_FALSE(playback::editor::input::shouldMCBEConsumeMouse());

    playback::editor::input::detail::storeUiVisible(false);
    EXPECT_FALSE(playback::editor::input::isUiVisible());
    EXPECT_FALSE(playback::editor::input::isUiKeyboardCaptured());
    EXPECT_TRUE(playback::editor::input::shouldMCBEConsumeMouse());

    (void)playback::exporting::setExportActivityActive(true);
    EXPECT_FALSE(playback::editor::input::shouldMCBEConsumeMouse());
}

TEST(TouchAndInputCoreTest, OverlayOwnsPointerDownPriority) {
    EXPECT_FALSE(overlayOwnsPointerDown(false, false, false));
    EXPECT_TRUE(overlayOwnsPointerDown(false, true, false));
    EXPECT_TRUE(overlayOwnsPointerDown(true, false, false));
    EXPECT_TRUE(overlayOwnsPointerDown(true, true, false));

    EXPECT_FALSE(overlayOwnsPointerDown(false, false, true));
    EXPECT_FALSE(overlayOwnsPointerDown(false, true, true));
    EXPECT_FALSE(overlayOwnsPointerDown(true, false, true));
    EXPECT_FALSE(overlayOwnsPointerDown(true, true, true));
}

TEST(TouchAndInputCoreTest, RoutesTouchWithPassthroughExclusionRectsOverConsumeAllOverlay) {
    TouchPointerTracker      tracker;
    std::vector<RectF> const overlayRects{
        RectF{0.0f, 0.0f, 1280.0f, 720.0f}
    };
    tracker.setOverlayHitRects(overlayRects, true);
    tracker.setPassthroughExclusionRects({
        RectF{528.0f, 0.0f, 224.0f, 96.0f}
    });

    // Points inside the native top exclusion rect pass through even with consumeAll = true.
    EXPECT_TRUE(tracker.isInPassthroughExclusion(640.0f, 48.0f));
    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::Down, 1, 640.0f, 48.0f));
    EXPECT_FALSE(tracker.isCaptured(1));
    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::Move, 1, 650.0f, 52.0f));
    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::Up, 1, 650.0f, 52.0f));
    EXPECT_EQ(tracker.capturedCount(), 0u);

    // Points outside the exclusion rect remain captured by the overlay.
    EXPECT_FALSE(tracker.isInPassthroughExclusion(100.0f, 48.0f));
    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::Down, 2, 100.0f, 48.0f));
    EXPECT_TRUE(tracker.isCaptured(2));
    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::Move, 2, 120.0f, 60.0f));
    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::Up, 2, 120.0f, 60.0f));
    EXPECT_FALSE(tracker.isCaptured(2));
    EXPECT_EQ(tracker.capturedCount(), 0u);
}

TEST(TouchAndInputCoreTest, CompactInspectorKeepsMovementAndViewportLookIndependent) {
    using Action = TouchPointerAction;
    TouchPointerTracker        tracker;
    std::array<RectF, 1> const inspector{
        RectF{800.0f, 0.0f, 200.0f, 500.0f}
    };
    tracker.setOverlayHitRects(inspector, false);

    EXPECT_FALSE(tracker.routeTouch(Action::Down, 0, 100.0f, 300.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::PointerDown, 2, 600.0f, 200.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerDown, 1, 900.0f, 100.0f));
    EXPECT_EQ(tracker.capturedCount(), 1u);
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 0, 110.0f, 320.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 2, 850.0f, 200.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::Move, 1, 650.0f, 100.0f));

    EXPECT_TRUE(tracker.routeTouch(Action::PointerUp, 1, 650.0f, 100.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 0, 120.0f, 325.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 2, 860.0f, 200.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerDown, 1, 900.0f, 100.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::PointerUp, 2, 860.0f, 200.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::Move, 1, 600.0f, 100.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 0, 130.0f, 330.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerUp, 1, 600.0f, 100.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::Up, 0, 130.0f, 330.0f));
    EXPECT_EQ(tracker.capturedCount(), 0u);
}

TEST(TouchAndInputCoreTest, ModalCapturesNewTouchesAndRespectsExplicitExclusionsUntilRemoved) {
    using Action = TouchPointerAction;
    TouchPointerTracker tracker;
    EXPECT_FALSE(tracker.routeTouch(Action::Down, 0, 100.0f, 300.0f));
    tracker.setOverlayHitRects({}, true);
    tracker.setPassthroughExclusionRects({
        RectF{400.0f, 0.0f, 200.0f, 60.0f}
    });
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 0, 110.0f, 300.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerDown, 1, 110.0f, 300.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::PointerDown, 2, 500.0f, 30.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::Move, 1, 500.0f, 30.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 2, 500.0f, 300.0f));

    tracker.setPassthroughExclusionRects({});
    EXPECT_FALSE(tracker.routeTouch(Action::PointerUp, 2, 500.0f, 30.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerDown, 2, 500.0f, 30.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerUp, 1, 500.0f, 30.0f));
    EXPECT_TRUE(tracker.isCaptured(2));
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 0, 110.0f, 300.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::Cancel, 2, 500.0f, 30.0f));
    EXPECT_EQ(tracker.capturedCount(), 0u);
}

TEST(TouchAndInputCoreTest, DetectsDirectionalZoneWithTopExclusion) {
    GestureOutput const defaultOut{};
    EXPECT_FALSE(defaultOut.passthroughTouchActive);
    EXPECT_FALSE(defaultOut.passthroughDirectionalActive);

    GestureRecognizer recognizer;
    constexpr float   kW      = 1000.0f;
    constexpr float   kH      = 500.0f;
    constexpr float   kExMinX = 0.0f;
    constexpr float   kExMinY = 0.0f;
    constexpr float   kExMaxX = 220.0f;
    constexpr float   kExMaxY = 180.0f;

    EXPECT_FALSE(recognizer.hasTouchInDirectionalZone(kW, kH, kExMinX, kExMinY, kExMaxX, kExMaxY));

    // Left directional zone hit (x <= 0.36 * W, y >= 0.22 * H), outside top exclusion.
    recognizer.onTouchDown(1, 100.0f, 300.0f, 0);
    EXPECT_TRUE(recognizer.hasTouchInDirectionalZone(kW, kH, kExMinX, kExMinY, kExMaxX, kExMaxY));
    // Dragged into center keeps true because start point is in the directional zone.
    recognizer.onTouchMove(1, 500.0f, 300.0f, 16);
    EXPECT_TRUE(recognizer.hasTouchInDirectionalZone(kW, kH, kExMinX, kExMinY, kExMaxX, kExMaxY));
    recognizer.onTouchUp(1, 32);
    EXPECT_FALSE(recognizer.hasTouchInDirectionalZone(kW, kH, kExMinX, kExMinY, kExMaxX, kExMaxY));

    // Top exclusion suppresses directional zone even when inside x <= 0.36 * W && y >= 0.22 * H.
    recognizer.onTouchDown(2, 100.0f, 150.0f, 40);
    EXPECT_FALSE(recognizer.hasTouchInDirectionalZone(kW, kH, kExMinX, kExMinY, kExMaxX, kExMaxY));
    recognizer.onTouchUp(2, 56);

    // Center deadzone returns false; right directional zone (x >= 0.70 * W && y >= 0.22 * H) returns true.
    recognizer.onTouchDown(3, 500.0f, 300.0f, 60);
    EXPECT_FALSE(recognizer.hasTouchInDirectionalZone(kW, kH, kExMinX, kExMinY, kExMaxX, kExMaxY));
    recognizer.onTouchMove(3, 720.0f, 300.0f, 76);
    EXPECT_TRUE(recognizer.hasTouchInDirectionalZone(kW, kH, kExMinX, kExMinY, kExMaxX, kExMaxY));
    recognizer.onTouchCancel();
    EXPECT_FALSE(recognizer.hasTouchInDirectionalZone(kW, kH, kExMinX, kExMinY, kExMaxX, kExMaxY));
}

TEST(TouchAndInputCoreTest, CompactTimelineZoomPanRulerAndScrollbar) {
    CompactTimelineZoomModel model;
    constexpr float          kTotal = 1000.0f;

    EXPECT_FLOAT_EQ(model.zoom(), 1.0f);
    EXPECT_FALSE(model.isZoomed());
    auto range = model.viewRange(kTotal);
    EXPECT_FLOAT_EQ(range.startTick, 0.0f);
    EXPECT_FLOAT_EQ(range.endTick, 1000.0f);
    auto thumb = model.scrollbarThumb(kTotal);
    EXPECT_FLOAT_EQ(thumb.startNorm, 0.0f);
    EXPECT_FLOAT_EQ(thumb.endNorm, 1.0f);

    // Discrete zoom stops: 1 -> 2 -> 4 -> 8 -> 16 -> 16
    model.zoomIn(500.0f, kTotal);
    EXPECT_FLOAT_EQ(model.zoom(), 2.0f);
    EXPECT_TRUE(model.isZoomed());
    range = model.viewRange(kTotal);
    EXPECT_NEAR(range.startTick, 250.0f, 0.01f);
    EXPECT_NEAR(range.endTick, 750.0f, 0.01f);
    EXPECT_NEAR(model.tickToNorm(500.0f, kTotal), 0.5f, 0.001f);
    EXPECT_NEAR(model.normToTick(0.5f, kTotal), 500.0f, 0.01f);

    thumb = model.scrollbarThumb(kTotal);
    EXPECT_NEAR(thumb.startNorm, 0.25f, 0.001f);
    EXPECT_NEAR(thumb.endNorm, 0.75f, 0.001f);

    model.panByNorm(0.5f, kTotal);
    range = model.viewRange(kTotal);
    EXPECT_NEAR(range.startTick, 500.0f, 0.01f);
    EXPECT_NEAR(range.endTick, 1000.0f, 0.01f);

    model.panToThumbStartNorm(0.0f, kTotal);
    range = model.viewRange(kTotal);
    EXPECT_NEAR(range.startTick, 0.0f, 0.01f);
    EXPECT_NEAR(range.endTick, 500.0f, 0.01f);

    model.ensureTickVisible(800.0f, kTotal);
    range = model.viewRange(kTotal);
    EXPECT_NEAR(range.startTick, 300.0f, 0.01f);
    EXPECT_NEAR(range.endTick, 800.0f, 0.01f);

    model.zoomIn(550.0f, kTotal);
    EXPECT_FLOAT_EQ(model.zoom(), 4.0f);
    model.applyPinch(2.0f, 0.5f, kTotal);
    EXPECT_FLOAT_EQ(model.zoom(), 8.0f);
    model.zoomIn(550.0f, kTotal);
    EXPECT_FLOAT_EQ(model.zoom(), 16.0f);
    model.zoomIn(550.0f, kTotal);
    EXPECT_FLOAT_EQ(model.zoom(), 16.0f);
    model.zoomOut(550.0f, kTotal);
    EXPECT_FLOAT_EQ(model.zoom(), 8.0f);

    model.resetZoom();
    EXPECT_FLOAT_EQ(model.zoom(), 1.0f);
    EXPECT_FALSE(model.isZoomed());

    auto const r1 = CompactTimelineZoomModel::chooseRulerIntervals(1000.0f, 760.0f);
    EXPECT_EQ(r1.majorTicks, 100);
    EXPECT_EQ(r1.minorTicks, 20);
    auto const r2 = CompactTimelineZoomModel::chooseRulerIntervals(100.0f, 760.0f);
    EXPECT_EQ(r2.majorTicks, 10);
    EXPECT_EQ(r2.minorTicks, 10);
    auto const r3 = CompactTimelineZoomModel::chooseRulerIntervals(400.0f, 760.0f);
    EXPECT_EQ(r3.majorTicks, 40);
    EXPECT_EQ(r3.minorTicks, 10);
}

TEST(TouchAndInputCoreTest, UnzoomedCompactRulerTerminatesNearIntMax) {
    CompactTimelineZoomModel const model;
    for (int const durationTicks : {2147483520, std::numeric_limits<int>::max()}) {
        auto const view                         = model.viewRange(static_cast<float>(durationTicks));
        auto const intervals                    = model.chooseRulerIntervals(view.endTick - view.startTick, 760.0f);
        auto const [firstMinor, lastTick, step] = model.rulerBounds(view, durationTicks, intervals);
        ASSERT_EQ(firstMinor, 0);
        ASSERT_EQ(lastTick, durationTicks);
        ASSERT_TRUE(step > 0 && step <= durationTicks);

        int     count    = 0;
        int64_t previous = -1;
        auto    tick     = firstMinor;
        for (; tick <= lastTick; tick += step) {
            ASSERT_TRUE(++count <= 4097);
            ASSERT_TRUE(tick >= 0 && tick > previous);
            previous = tick;
        }
        EXPECT_TRUE(count > 1);
        // The terminating increment must pass INT_MAX without wrapping.
        EXPECT_TRUE(tick > std::numeric_limits<int>::max());
    }
}

TEST(TouchAndInputCoreTest, CompactMovementAutoHideAndFreeCameraMotionDetector) {
    CompactMovementAutoHide autoHide;
    EXPECT_FALSE(autoHide.isHidden());

    // Moving hides immediately.
    EXPECT_TRUE(autoHide.update({.directionalTouchActive = true, .nowSec = 1.0}));
    EXPECT_TRUE(autoHide.isHidden());

    // Release stays hidden before kRestoreDelaySec, restores at >= kRestoreDelaySec.
    EXPECT_TRUE(autoHide.update({.nowSec = 1.50}));
    EXPECT_TRUE(autoHide.isHidden());
    EXPECT_FALSE(autoHide.update({.nowSec = 1.60}));
    EXPECT_FALSE(autoHide.isHidden());

    // Hold / pinned / multiTrack / interactingWithDock force visible immediately.
    EXPECT_TRUE(autoHide.update({.freeCameraTranslating = true, .nowSec = 2.0}));
    EXPECT_FALSE(autoHide.update({.pinned = true, .freeCameraTranslating = true, .nowSec = 2.1}));
    EXPECT_TRUE(autoHide.update({.directionalTouchActive = true, .nowSec = 3.0}));
    EXPECT_FALSE(autoHide.update({.multiTrackOpen = true, .directionalTouchActive = true, .nowSec = 3.1}));
    EXPECT_TRUE(autoHide.update({.directionalTouchActive = true, .nowSec = 4.0}));
    EXPECT_FALSE(autoHide.update({.interactingWithDock = true, .directionalTouchActive = true, .nowSec = 4.1}));
    autoHide.reset();
    EXPECT_FALSE(autoHide.isHidden());

    FreeCameraMotionDetector detector;
    EXPECT_FALSE(detector.update(false, 0.0f, 0.0f, 0.0f));
    EXPECT_FALSE(detector.update(true, 1.0f, 2.0f, 3.0f));
    EXPECT_FALSE(detector.update(true, 1.01f, 2.0f, 3.0f));
    EXPECT_TRUE(detector.update(true, 1.02f, 2.0f, 3.0f));
    EXPECT_FALSE(detector.update(false, 5.0f, 5.0f, 5.0f));
    EXPECT_FALSE(detector.update(true, 5.0f, 5.0f, 5.0f));
}

TEST(TouchAndInputCoreTest, CompactTimelineIgnoresCameraJitterAndTeleports) {
    FreeCameraMotionDetector detector;
    CompactMovementAutoHide  autoHide;
    auto const               hiddenAt = [&](double time, float x, float y, float z) {
        return autoHide.update({.freeCameraTranslating = detector.update(true, x, y, z), .nowSec = time});
    };

    EXPECT_FALSE(hiddenAt(0.0, 0.0f, 0.0f, 0.0f));
    EXPECT_FALSE(hiddenAt(0.1, 0.0f, 0.0f, 0.0f));
    EXPECT_FALSE(hiddenAt(0.2, 0.005f, -0.005f, 0.005f));
    EXPECT_FALSE(hiddenAt(0.3, 100.0f, 64.0f, -30.0f));
    EXPECT_TRUE(hiddenAt(0.4, 100.0f, 64.0f, -29.75f));
}

TEST(TouchAndInputCoreTest, FreeCameraMotionIncludesStepLimitAndRebasesAboveIt) {
    FreeCameraMotionDetector detector;
    EXPECT_FALSE(detector.update(true, 0.0f, 0.0f, 0.0f));
    EXPECT_TRUE(detector.update(true, 2.5f, 0.0f, 0.0f));
    EXPECT_FALSE(detector.update(true, 2.5f, 2.0f, 2.0f));
    EXPECT_TRUE(detector.update(true, 2.5f, 2.1f, 2.0f));
}

} // namespace
} // namespace playback::core::ui
