#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/InputModeTracker.h"
#include "playback/core/ui/UiMetrics.h"
#include "playback/core/util/StateStore.h"
#include "playback/state/feedback/FeedbackQueue.h"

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

void testFreeCameraStep() {
    using playback::core::camera::applyFreeCameraStep;
    using playback::core::camera::FreeCameraPose;
    using playback::core::camera::wrapDegrees180;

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

void testStateStore() {
    using playback::core::util::StateStore;

    StateStore<int> store{10};
    CHECK(store.value() == 10);
    CHECK(store.version() == 0);

    int        notifiedCount = 0;
    int        lastValue     = 0;
    auto const subId         = store.subscribe([&](int const& value) {
        ++notifiedCount;
        lastValue = value;
    });

    store.set(20);
    CHECK(store.value() == 20);
    CHECK(store.version() == 1);
    CHECK(notifiedCount == 1);
    CHECK(lastValue == 20);

    // void-returning update always increments & notifies.
    store.update([](int& value) { value += 5; });
    CHECK(store.value() == 25);
    CHECK(store.version() == 2);
    CHECK(notifiedCount == 2);
    CHECK(lastValue == 25);

    // bool-returning update returning false does NOT increment or notify.
    store.update([](int&) { return false; });
    CHECK(store.value() == 25);
    CHECK(store.version() == 2);
    CHECK(notifiedCount == 2);

    // bool-returning update returning true increments & notifies.
    store.update([](int& value) {
        value = 42;
        return true;
    });
    CHECK(store.value() == 42);
    CHECK(store.version() == 3);
    CHECK(notifiedCount == 3);
    CHECK(lastValue == 42);

    store.unsubscribe(subId);
    store.set(99);
    CHECK(store.value() == 99);
    CHECK(store.version() == 4);
    CHECK(notifiedCount == 3);
}

void testFeedbackQueue() {
    using playback::state::feedback::FeedbackQueue;
    using playback::state::feedback::ToastSeverity;

    FeedbackQueue queue;
    CHECK(!queue.state().toast.visible);
    CHECK(!queue.state().error.open);
    CHECK(queue.store().version() == 0);

    queue.showToast("Saved", 2.0f, ToastSeverity::Success);
    CHECK(queue.state().toast.visible);
    CHECK(queue.state().toast.message == "Saved");
    CHECK(queue.state().toast.severity == ToastSeverity::Success);
    CHECK(near(queue.state().toast.elapsedSec, 0.0f));
    CHECK(near(queue.state().toast.durationSec, 2.0f));
    CHECK(queue.store().version() == 1);

    // Non-positive or non-finite dt is ignored.
    queue.tick(0.0f);
    queue.tick(-1.0f);
    queue.tick(std::numeric_limits<float>::quiet_NaN());
    CHECK(queue.store().version() == 1);

    queue.tick(1.0f);
    CHECK(queue.state().toast.visible);
    CHECK(near(queue.state().toast.elapsedSec, 1.0f));
    CHECK(queue.store().version() == 2);

    // Expiry clears toast.
    queue.tick(1.0f);
    CHECK(!queue.state().toast.visible);
    CHECK(queue.state().toast.message.empty());
    CHECK(queue.store().version() == 3);

    // Clearing already-empty toast is a no-op.
    queue.clearToast();
    CHECK(queue.store().version() == 3);

    queue.showToast("Temp", 5.0f, ToastSeverity::Warning);
    CHECK(queue.state().toast.visible);
    CHECK(queue.store().version() == 4);
    queue.clearToast();
    CHECK(!queue.state().toast.visible);
    CHECK(queue.store().version() == 5);

    queue.showError("Export Failed", "Disk full");
    CHECK(queue.state().error.open);
    CHECK(queue.state().error.title == "Export Failed");
    CHECK(queue.state().error.message == "Disk full");
    CHECK(queue.store().version() == 6);

    queue.dismissError();
    CHECK(!queue.state().error.open);
    CHECK(queue.state().error.title.empty());
    CHECK(queue.state().error.message.empty());
    CHECK(queue.store().version() == 7);
}

} // namespace

void runCompactTouchLayoutTests() {
    gFailureCount = 0;
    testFreeCameraStep();
    testInputModeTrackerOrthogonalCapabilities();
    testDisplayMetricsAndUiMetrics();
    testStateStore();
    testFeedbackQueue();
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
