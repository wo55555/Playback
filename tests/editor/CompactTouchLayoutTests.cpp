#include "playback/core/ui/CompactLayoutModel.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/InputModeTracker.h"
#include "playback/core/ui/TouchJoystickModel.h"
#include "playback/core/ui/UiMetrics.h"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>

namespace {

using namespace playback::core::ui;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) {
        return;
    }
    std::cerr << "FAIL CompactTouchLayoutTests line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

bool near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

#define CHECK(cond) check((cond), #cond, __LINE__)

void testTopBarDensityAndDetents() {
    CHECK(resolveTopBarDensity(580.0f) == CompactTopBarDensity::IconOnly);
    CHECK(resolveTopBarDensity(619.9f) == CompactTopBarDensity::IconOnly);
    CHECK(resolveTopBarDensity(620.0f) == CompactTopBarDensity::CompactLabels);
    CHECK(resolveTopBarDensity(720.0f) == CompactTopBarDensity::CompactLabels);
    CHECK(resolveTopBarDensity(859.9f) == CompactTopBarDensity::CompactLabels);
    CHECK(resolveTopBarDensity(860.0f) == CompactTopBarDensity::FullLabels);
    CHECK(resolveTopBarDensity(960.0f) == CompactTopBarDensity::FullLabels);

    CHECK(snapTimelineDetent(0.05f) == TimelineSheetDetent::Collapsed);
    CHECK(snapTimelineDetent(0.159f) == TimelineSheetDetent::Collapsed);
    CHECK(snapTimelineDetent(0.16f) == TimelineSheetDetent::Compact);
    CHECK(snapTimelineDetent(0.30f) == TimelineSheetDetent::Compact);
    CHECK(snapTimelineDetent(0.439f) == TimelineSheetDetent::Compact);
    CHECK(snapTimelineDetent(0.44f) == TimelineSheetDetent::Expanded);
    CHECK(snapTimelineDetent(0.50f) == TimelineSheetDetent::Expanded);

    CHECK(near(detentHeightRatio(TimelineSheetDetent::Collapsed, 600.0f), 0.0f));
    CHECK(near(detentHeightRatio(TimelineSheetDetent::Compact, 600.0f), 0.34f));
    CHECK(near(detentHeightRatio(TimelineSheetDetent::Compact, 420.0f), 0.38f));
    CHECK(near(detentHeightRatio(TimelineSheetDetent::Expanded, 600.0f), 0.54f));
    CHECK(near(detentHeightRatio(TimelineSheetDetent::Expanded, 420.0f), 0.58f));
}

void testSafeAreaRect() {
    auto normal = computeSafeAreaRect(SafeAreaInsets{48.0f, 24.0f, 32.0f, 16.0f}, 1920.0f, 1080.0f);
    CHECK(near(normal.minX, 48.0f));
    CHECK(near(normal.minY, 24.0f));
    CHECK(near(normal.width, 1840.0f));
    CHECK(near(normal.height, 1040.0f));

    auto negative = computeSafeAreaRect(SafeAreaInsets{-10.0f, -20.0f, -5.0f, -8.0f}, 1280.0f, 720.0f);
    CHECK(near(negative.minX, 0.0f));
    CHECK(near(negative.minY, 0.0f));
    CHECK(near(negative.width, 1280.0f));
    CHECK(near(negative.height, 720.0f));

    auto extreme = computeSafeAreaRect(SafeAreaInsets{500.0f, 400.0f, 500.0f, 400.0f}, 800.0f, 600.0f);
    CHECK(extreme.minX >= 0.0f && extreme.minY >= 0.0f);
    CHECK(extreme.width >= 1.0f && extreme.height >= 1.0f);
    CHECK(extreme.minX + extreme.width <= 800.0f);
    CHECK(extreme.minY + extreme.height <= 600.0f);

    auto tiny = computeSafeAreaRect(SafeAreaInsets{50.0f, 50.0f, 50.0f, 50.0f}, 0.0f, -10.0f);
    CHECK(tiny.width >= 1.0f && tiny.height >= 1.0f);
}

void testWorkspaceLayoutInvariants() {
    auto safe = computeSafeAreaRect(SafeAreaInsets{24.0f, 12.0f, 24.0f, 12.0f}, 1600.0f, 900.0f);

    CompactWorkspaceInput collapsedIn{};
    collapsedIn.safe             = safe;
    collapsedIn.dpiScale         = 2.0f;
    collapsedIn.uiScale          = 1.0f;
    collapsedIn.timelineDetent   = TimelineSheetDetent::Collapsed;
    collapsedIn.showMiniScrubber = true;

    auto collapsed = computeCompactWorkspaceLayout(collapsedIn);
    CHECK(collapsed.topBarDensity == CompactTopBarDensity::CompactLabels);
    CHECK(near(
        collapsed.topBarHeight + collapsed.viewportHeight + collapsed.dockTotalHeight + collapsed.timelineHeight,
        safe.height
    ));
    CHECK(near(collapsed.topBarY, safe.minY));
    CHECK(near(collapsed.viewportY, collapsed.topBarY + collapsed.topBarHeight));
    CHECK(near(collapsed.dockY, collapsed.viewportY + collapsed.viewportHeight));
    CHECK(near(collapsed.timelineY, collapsed.dockY + collapsed.dockTotalHeight));
    CHECK(collapsed.miniScrubberHeight > 0.0f);
    CHECK(near(collapsed.timelineHeight, 0.0f));

    CompactWorkspaceInput expandedIn = collapsedIn;
    expandedIn.timelineDetent        = TimelineSheetDetent::Expanded;
    auto expanded                    = computeCompactWorkspaceLayout(expandedIn);
    CHECK(near(expanded.miniScrubberHeight, 0.0f));
    CHECK(expanded.timelineHeight > 0.0f);
    CHECK(near(
        expanded.topBarHeight + expanded.viewportHeight + expanded.dockTotalHeight + expanded.timelineHeight,
        safe.height
    ));

    // Portrait phone (< 520dp) uses ~88% width drawer vs landscape tablet (>= 520dp) drawerRatio clamped [300, 460].
    CompactWorkspaceInput phoneIn{};
    phoneIn.safe     = CompactSafeRect{0.0f, 0.0f, 400.0f, 800.0f};
    phoneIn.dpiScale = 1.0f;
    auto phone       = computeCompactWorkspaceLayout(phoneIn);
    CHECK(near(phone.drawerWidth, 400.0f * 0.88f));

    CompactWorkspaceInput tabletIn{};
    tabletIn.safe             = CompactSafeRect{0.0f, 0.0f, 1000.0f, 700.0f};
    tabletIn.dpiScale         = 1.0f;
    tabletIn.drawerWidthRatio = 0.40f;
    auto tablet               = computeCompactWorkspaceLayout(tabletIn);
    CHECK(near(tablet.drawerWidth, 400.0f));
    CHECK(tablet.topBarDensity == CompactTopBarDensity::FullLabels);
}

void testMiniScrubberMapping() {
    CHECK(miniScrubberTickFromX(150.0f, 100.0f, 300.0f, 0) == 0);
    CHECK(miniScrubberTickFromX(150.0f, 100.0f, 100.0f, 100) == 0);
    CHECK(near(miniScrubberXFromTick(50, 100.0f, 300.0f, 0), 100.0f));

    CHECK(miniScrubberTickFromX(50.0f, 100.0f, 300.0f, 200) == 0);
    CHECK(miniScrubberTickFromX(350.0f, 100.0f, 300.0f, 200) == 200);
    CHECK(near(miniScrubberXFromTick(-10, 100.0f, 300.0f, 200), 100.0f));
    CHECK(near(miniScrubberXFromTick(999, 100.0f, 300.0f, 200), 300.0f));

    float const x = miniScrubberXFromTick(73, 100.0f, 300.0f, 200);
    CHECK(miniScrubberTickFromX(x, 100.0f, 300.0f, 200) == 73);
}

void testVirtualJoystick() {
    // Deadzone
    auto dz = evaluateVirtualJoystick(5.0f, 5.0f, 100.0f, 0.14f);
    CHECK(near(dz.right, 0.0f));
    CHECK(near(dz.forward, 0.0f));
    CHECK(near(dz.magnitude, 0.0f));
    CHECK(near(dz.thumbOffsetX, 5.0f));
    CHECK(near(dz.thumbOffsetY, 5.0f));

    // Screen up (-dy) -> +forward
    auto up = evaluateVirtualJoystick(0.0f, -100.0f, 100.0f);
    CHECK(near(up.right, 0.0f));
    CHECK(near(up.forward, 1.0f));
    CHECK(near(up.magnitude, 1.0f));
    CHECK(near(up.thumbOffsetY, -100.0f));

    // Screen right (+dx) -> +right
    auto right = evaluateVirtualJoystick(100.0f, 0.0f, 100.0f);
    CHECK(near(right.right, 1.0f));
    CHECK(near(right.forward, 0.0f));
    CHECK(near(right.magnitude, 1.0f));

    // Rim clamp
    auto clamped = evaluateVirtualJoystick(200.0f, 0.0f, 80.0f);
    CHECK(near(clamped.thumbOffsetX, 80.0f));
    CHECK(near(clamped.thumbOffsetY, 0.0f));
    CHECK(near(clamped.magnitude, 1.0f));
    CHECK(near(clamped.right, 1.0f));

    // NaN safety
    float const nanVal = std::numeric_limits<float>::quiet_NaN();
    auto        nanOut = evaluateVirtualJoystick(nanVal, 10.0f, 100.0f);
    CHECK(near(nanOut.right, 0.0f) && near(nanOut.forward, 0.0f) && near(nanOut.magnitude, 0.0f));
}

void testFreeCameraStep() {
    // Yaw 0 deg: forward -> +Z, right -> -X
    auto p0 = applyFreeCameraStep(FreeCameraPose{0.0f, 10.0f, 0.0f, 0.0f, 0.0f}, 2.0f, 3.0f, 1.5f, 0.0f, 0.0f);
    CHECK(near(p0.x, -3.0f) && near(p0.y, 11.5f) && near(p0.z, 2.0f));

    // Yaw 90 deg: forward -> -X, right -> -Z
    auto p90 = applyFreeCameraStep(FreeCameraPose{0.0f, 0.0f, 0.0f, 90.0f, 0.0f}, 2.0f, 3.0f, 0.0f, 0.0f, 0.0f);
    CHECK(near(p90.x, -2.0f) && near(p90.z, -3.0f));

    // Yaw 180 deg: forward -> -Z, right -> +X
    auto p180 = applyFreeCameraStep(FreeCameraPose{0.0f, 0.0f, 0.0f, 180.0f, 0.0f}, 2.0f, 3.0f, 0.0f, 0.0f, 0.0f);
    CHECK(near(p180.x, 3.0f) && near(p180.z, -2.0f));

    // Yaw -90 deg: forward -> +X, right -> +Z
    auto pNeg90 = applyFreeCameraStep(FreeCameraPose{0.0f, 0.0f, 0.0f, -90.0f, 0.0f}, 2.0f, 3.0f, 0.0f, 0.0f, 0.0f);
    CHECK(near(pNeg90.x, 2.0f) && near(pNeg90.z, 3.0f));

    // Pitch clamp +/-89 deg and yaw wrapping [-180, 180]
    auto clamped = applyFreeCameraStep(FreeCameraPose{0.0f, 0.0f, 0.0f, 170.0f, 80.0f}, 0.0f, 0.0f, 0.0f, 20.0f, 50.0f);
    CHECK(near(clamped.yawDeg, -170.0f));
    CHECK(near(clamped.pitchDeg, 89.0f));

    auto clampedLow =
        applyFreeCameraStep(FreeCameraPose{0.0f, 0.0f, 0.0f, -170.0f, -80.0f}, 0.0f, 0.0f, 0.0f, -20.0f, -50.0f);
    CHECK(near(clampedLow.yawDeg, 170.0f));
    CHECK(near(clampedLow.pitchDeg, -89.0f));

    CHECK(near(wrapDegrees180(540.0f), 180.0f) || near(wrapDegrees180(540.0f), -180.0f));
    CHECK(near(wrapDegrees180(-360.0f), 0.0f));
}

void testInputModeTrackerOrthogonalCapabilities() {
    using playback::ports::InputCapabilities;
    using playback::ports::InputMode;
    using playback::ports::PrimaryPointer;

    InputModeTracker tracker(InputMode::Touch);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, false, false}));
    CHECK(tracker.activeMode() == InputMode::Touch);

    // Hardware keyboard press keeps Touch as primaryPointer while enabling hasKeyboard.
    tracker.onKeyboardKey(100);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, true, false}));
    CHECK(tracker.activeMode() == InputMode::Touch);

    // Pointer move below deadzone does not flip primaryPointer.
    tracker.onPointerMove(2.0f, 2.0f, 200);
    CHECK(tracker.capabilities().primaryPointer == PrimaryPointer::Touch);

    // Touch reinforces current pointer; mouse move within debounce window is ignored.
    tracker.onTouchEvent(200);
    tracker.onPointerMove(4.0f, 0.0f, 300);
    CHECK(tracker.capabilities().primaryPointer == PrimaryPointer::Touch);

    // Mouse move >= deadzone after debounce flips primaryPointer to Mouse and keeps hasKeyboard.
    tracker.onPointerMove(4.0f, 0.0f, 500);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Mouse, true, false}));
    CHECK(tracker.activeMode() == InputMode::MouseKeyboard);

    // Touch after debounce flips primaryPointer back to Touch while preserving hasKeyboard.
    tracker.onTouchEvent(800);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, true, false}));
    CHECK(tracker.activeMode() == InputMode::Touch);

    // Gamepad and explicit setters mutate peripheral flags without altering primaryPointer.
    tracker.onGamepadInput(900);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, true, true}));
    tracker.setHasKeyboard(false);
    tracker.setHasGamepad(false);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, false, false}));

    // Engine sync respects orthogonal gamepad and pointer debounce.
    tracker.syncEngineInputMode(InputMode::Gamepad, 950);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, false, true}));
    tracker.syncEngineInputMode(InputMode::MouseKeyboard, 1100);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Mouse, false, true}));

    // Simulated mode overrides capabilities() while preserving detectedCapabilities().
    tracker.setSimulatedInputMode(InputMode::Touch);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, false, false}));
    CHECK((tracker.detectedCapabilities() == InputCapabilities{PrimaryPointer::Mouse, false, true}));

    tracker.setSimulatedInputMode(InputMode::Gamepad);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Touch, false, true}));

    tracker.setSimulatedInputMode(InputMode::MouseKeyboard);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Mouse, true, false}));

    tracker.setSimulatedInputMode(std::nullopt);
    CHECK((tracker.capabilities() == InputCapabilities{PrimaryPointer::Mouse, false, true}));
}

void testDisplayMetricsAndUiMetrics() {
    using playback::ports::InputCapabilities;
    using playback::ports::InputMode;
    using playback::ports::PrimaryPointer;

    // Touch + no keyboard on compact phone (< 480dp height) -> soft keyboard & virtual joystick enabled, 48dp touch
    // baseline.
    {
        DisplayMetrics dm{};
        dm.framebufferWidth  = 800.0f;
        dm.framebufferHeight = 450.0f;
        dm.dpiScale          = 1.0f;
        dm.setInputCapabilities(InputCapabilities{PrimaryPointer::Touch, false, false});
        CHECK(dm.activeInput == InputMode::Touch);
        CHECK(dm.resolveLayoutClass() == LayoutClass::Compact);
        CHECK(dm.resolveProfile() == LayoutProfile::CompactTouch);

        auto const metrics = buildUiMetrics(dm);
        CHECK(metrics.isTouch());
        CHECK(!metrics.isMouse());
        CHECK(metrics.density == Density::Touch);
        CHECK(near(metrics.minHitSizePx, 48.0f));
        CHECK(near(metrics.rowHeightPx, 48.0f));
        CHECK(near(metrics.controlHeightPx, 44.0f));
        CHECK(near(metrics.iconRailWidthPx, 56.0f));
        CHECK(metrics.autoSoftKeyboard);
        CHECK(!metrics.showCustomCursor);
        CHECK(!metrics.enableHoverTooltips);
        CHECK(metrics.showVirtualJoystick);
    }

    // Touch + hardware keyboard on 1280x800 tablet -> Large desktop shell with touch metrics, autoSoftKeyboard
    // disabled.
    {
        DisplayMetrics dm{};
        dm.framebufferWidth  = 1280.0f;
        dm.framebufferHeight = 800.0f;
        dm.dpiScale          = 1.0f;
        dm.setInputCapabilities(InputCapabilities{PrimaryPointer::Touch, true, false});
        CHECK(dm.resolveLayoutClass() == LayoutClass::Large);
        CHECK(dm.resolveProfile() == LayoutProfile::Desktop);

        auto const metrics = buildUiMetrics(dm);
        CHECK(metrics.isTouch());
        CHECK(!metrics.isMouse());
        CHECK(metrics.hasKeyboard);
        CHECK(!metrics.autoSoftKeyboard);
        CHECK(!metrics.showCustomCursor);
        CHECK(!metrics.enableHoverTooltips);
        CHECK(metrics.showVirtualJoystick);
    }

    // Mouse + 1280x800 -> Large Desktop, mouse cursor & hover tooltips enabled.
    {
        DisplayMetrics dm{};
        dm.framebufferWidth  = 1280.0f;
        dm.framebufferHeight = 800.0f;
        dm.dpiScale          = 1.0f;
        dm.setInputCapabilities(InputCapabilities{PrimaryPointer::Mouse, true, false});
        CHECK(dm.activeInput == InputMode::MouseKeyboard);
        CHECK(dm.resolveLayoutClass() == LayoutClass::Large);
        CHECK(dm.resolveProfile() == LayoutProfile::Desktop);

        auto const metrics = buildUiMetrics(dm);
        CHECK(metrics.isMouse());
        CHECK(!metrics.isTouch());
        CHECK(near(metrics.minHitSizePx, 26.0f));
        CHECK(near(metrics.rowHeightPx, 24.0f));
        CHECK(near(metrics.controlHeightPx, 28.0f));
        CHECK(near(metrics.iconRailWidthPx, 44.0f));
        CHECK(metrics.showCustomCursor);
        CHECK(metrics.enableHoverTooltips);
        CHECK(!metrics.autoSoftKeyboard);
        CHECK(!metrics.showVirtualJoystick);
    }

    // Mouse + 800x480 narrow window -> Medium Desktop shell with mouse cursor & hover tooltips enabled.
    {
        DisplayMetrics dm{};
        dm.framebufferWidth  = 800.0f;
        dm.framebufferHeight = 480.0f;
        dm.dpiScale          = 1.0f;
        dm.setInputCapabilities(InputCapabilities{PrimaryPointer::Mouse, true, false});
        CHECK(dm.resolveLayoutClass() == LayoutClass::Medium);
        CHECK(dm.resolveProfile() == LayoutProfile::Desktop);

        auto const metrics = buildUiMetrics(dm);
        CHECK(metrics.isMouse());
        CHECK(!metrics.isTouch());
        CHECK(metrics.showCustomCursor);
        CHECK(metrics.enableHoverTooltips);
        CHECK(!metrics.autoSoftKeyboard);
        CHECK(!metrics.showVirtualJoystick);
    }

    // Mouse + tiny window (< 480dp height) -> CompactTouch with mouse cursor & hover tooltips enabled.
    {
        DisplayMetrics dm{};
        dm.framebufferWidth  = 600.0f;
        dm.framebufferHeight = 400.0f;
        dm.dpiScale          = 1.0f;
        dm.setInputCapabilities(InputCapabilities{PrimaryPointer::Mouse, true, false});
        CHECK(dm.resolveLayoutClass() == LayoutClass::Compact);
        CHECK(dm.resolveProfile() == LayoutProfile::CompactTouch);

        auto const metrics = buildUiMetrics(dm);
        CHECK(metrics.isMouse());
        CHECK(!metrics.isTouch());
        CHECK(metrics.showCustomCursor);
        CHECK(metrics.enableHoverTooltips);
        CHECK(!metrics.autoSoftKeyboard);
        CHECK(!metrics.showVirtualJoystick);
    }
}

} // namespace

void runCompactTouchLayoutTests() {
    gFailureCount = 0;
    testTopBarDensityAndDetents();
    testSafeAreaRect();
    testWorkspaceLayoutInvariants();
    testMiniScrubberMapping();
    testVirtualJoystick();
    testFreeCameraStep();
    testInputModeTrackerOrthogonalCapabilities();
    testDisplayMetricsAndUiMetrics();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " CompactTouchLayout test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}

namespace {

struct CompactTouchLayoutAutoRunner {
    CompactTouchLayoutAutoRunner() { runCompactTouchLayoutTests(); }
} gCompactTouchLayoutAutoRunner;

} // namespace
