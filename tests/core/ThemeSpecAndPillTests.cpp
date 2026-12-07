#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/FloatingPillModel.h"
#include "playback/core/ui/ThemeSpec.h"
#include "playback/core/ui/UiMetrics.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>

namespace {

using namespace playback::core::ui;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) {
        return;
    }
    std::cerr << "FAIL ThemeSpecAndPillTests line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

bool near(float a, float b, float eps = 1e-2f) { return std::fabs(a - b) <= eps; }

#define CHECK(cond) check((cond), #cond, __LINE__)

void testRgba8AndColorScheme() {
    Rgba8 const c{0x12, 0x34, 0x56, 0x78};
    CHECK(c.toAbgr32() == 0x78563412u);

    Rgba8 const opaque{10, 20, 30, 255};
    CHECK(opaque.withAlpha(0.0f).a == 0);
    CHECK(opaque.withAlpha(-0.5f).a == 0);
    CHECK(opaque.withAlpha(1.0f).a == 255);
    CHECK(opaque.withAlpha(2.0f).a == 255);
    auto const half = opaque.withAlpha(0.5f);
    CHECK(half.r == 10 && half.g == 20 && half.b == 30);
    CHECK(half.a >= 127 && half.a <= 128);

    auto const byteAlpha = opaque.withAlphaByte(42);
    CHECK(byteAlpha.r == 10 && byteAlpha.g == 20 && byteAlpha.b == 30 && byteAlpha.a == 42);

    Rgba8 const red{255, 0, 0, 255};
    Rgba8 const blue{0, 0, 255, 255};
    auto const  zeroBlend = Rgba8::blendOver(red, blue, 0.0f);
    CHECK(zeroBlend.r == 0 && zeroBlend.g == 0 && zeroBlend.b == 255);
    auto const fullBlend = Rgba8::blendOver(red, blue, 1.0f);
    CHECK(fullBlend.r == 255 && fullBlend.g == 0 && fullBlend.b == 0);
    auto const midBlend = Rgba8::blendOver(red, blue, 0.5f);
    CHECK(midBlend.r >= 127 && midBlend.r <= 128);
    CHECK(midBlend.g == 0);
    CHECK(midBlend.b >= 127 && midBlend.b <= 128);

    ColorScheme const scheme = obsidianDarkColorScheme();
    CHECK(scheme.surfaceColor(SurfaceRole::Lowest).toAbgr32() == scheme.surfaceContainerLowest.toAbgr32());
    CHECK(scheme.surfaceColor(SurfaceRole::Low).toAbgr32() == scheme.surfaceContainerLow.toAbgr32());
    CHECK(scheme.surfaceColor(SurfaceRole::Default).toAbgr32() == scheme.surfaceContainer.toAbgr32());
    CHECK(scheme.surfaceColor(SurfaceRole::High).toAbgr32() == scheme.surfaceContainerHigh.toAbgr32());
    CHECK(scheme.surfaceColor(SurfaceRole::Highest).toAbgr32() == scheme.surfaceContainerHighest.toAbgr32());
    CHECK(scheme.surfaceColor(SurfaceRole::Lowest).toAbgr32() != scheme.surfaceColor(SurfaceRole::Highest).toAbgr32());
    auto const scrim = scheme.surfaceColor(SurfaceRole::Scrim);
    CHECK(scrim.a > 0 && scrim.a < 255);
    auto const glass     = scheme.surfaceColor(SurfaceRole::Glass);
    auto const glassElev = scheme.surfaceColor(SurfaceRole::GlassElevated);
    CHECK(glass.a > 0 && glassElev.a > 0);

    auto const base    = scheme.surfaceColor(SurfaceRole::Default);
    auto const tint    = scheme.primary;
    auto const none    = scheme.applyInteractionState(base, tint, InteractionState::None);
    auto const hover   = scheme.applyInteractionState(base, tint, InteractionState::Hover);
    auto const focus   = scheme.applyInteractionState(base, tint, InteractionState::Focus);
    auto const pressed = scheme.applyInteractionState(base, tint, InteractionState::Pressed);
    auto const dragged = scheme.applyInteractionState(base, tint, InteractionState::Dragged);
    CHECK(none.toAbgr32() == base.toAbgr32());
    CHECK(hover.toAbgr32() != base.toAbgr32());
    CHECK(focus.toAbgr32() != base.toAbgr32());
    CHECK(pressed.toAbgr32() != base.toAbgr32());
    CHECK(dragged.toAbgr32() != base.toAbgr32());
}

void testThemeSpecDimensionsAndShapes() {
    // Touch device (3.5x dpi, fontScale 1.25).
    {
        DisplayMetrics dm{};
        dm.framebufferWidth  = 2780.0f;
        dm.framebufferHeight = 1264.0f;
        dm.dpiScale          = 3.5f;
        dm.fontScale         = 1.25f;
        dm.activeInput       = playback::ports::InputMode::Touch;

        auto const metrics = buildUiMetrics(dm, 1.0f);
        auto const spec    = buildThemeSpec(metrics);
        CHECK(spec.touch);
        CHECK(spec.density == Density::Touch);
        CHECK(near(spec.dp, 3.5f));
        CHECK(near(spec.fontScale, 1.25f));
        CHECK(near(spec.dimens.buttonHeight(ButtonSize::Xs), 32.0f * spec.dp));
        CHECK(near(spec.dimens.buttonHeight(ButtonSize::Sm), 40.0f * spec.dp));
        CHECK(near(spec.dimens.buttonHeight(ButtonSize::Md), 44.0f * spec.dp));
        CHECK(near(spec.dimens.buttonHeight(ButtonSize::Lg), 48.0f * spec.dp));
    }

    // Pointer desktop (1.0x dpi, 1.25x uiScale).
    {
        DisplayMetrics dm{};
        dm.framebufferWidth  = 1600.0f;
        dm.framebufferHeight = 900.0f;
        dm.dpiScale          = 1.0f;
        dm.activeInput       = playback::ports::InputMode::MouseKeyboard;

        auto const metrics = buildUiMetrics(dm, 1.25f);
        auto const spec    = buildThemeSpec(metrics);
        CHECK(!spec.touch);
        CHECK(spec.density != Density::Touch);
        CHECK(near(spec.scale, 1.25f));
        CHECK(near(spec.dimens.buttonHeight(ButtonSize::Xs), 24.0f * spec.scale));
        CHECK(near(spec.dimens.buttonHeight(ButtonSize::Sm), 28.0f * spec.scale));
        CHECK(near(spec.dimens.buttonHeight(ButtonSize::Md), 34.0f * spec.scale));
        CHECK(near(spec.dimens.buttonHeight(ButtonSize::Lg), 40.0f * spec.scale));
    }

    // Concentric corner radii.
    CHECK(near(concentricInnerRadius(24.0f, 6.0f), 18.0f));
    CHECK(near(concentricInnerRadius(4.0f, 10.0f), 0.0f));
    CHECK(near(concentricOuterRadius(18.0f, 6.0f), 24.0f));
    CHECK(near(concentricInnerRadius(concentricOuterRadius(18.0f, 6.0f), 6.0f), 18.0f));

    // Shape role resolution.
    CHECK(near(resolveShapeRadius(ShapeRole::None, 48.0f, 1.0f), 0.0f));
    float const xs = resolveShapeRadius(ShapeRole::Xs, 100.0f, 1.0f);
    float const sm = resolveShapeRadius(ShapeRole::Sm, 100.0f, 1.0f);
    float const md = resolveShapeRadius(ShapeRole::Md, 100.0f, 1.0f);
    float const lg = resolveShapeRadius(ShapeRole::Lg, 100.0f, 1.0f);
    float const xl = resolveShapeRadius(ShapeRole::Xl, 100.0f, 1.0f);
    CHECK(xs > 0.0f && xs <= sm && sm <= md && md <= lg && lg <= xl);
    CHECK(near(resolveShapeRadius(ShapeRole::Pill, 36.0f, 1.0f), 18.0f));
    CHECK(near(resolveShapeRadius(ShapeRole::Circle, 48.0f, 1.0f), 24.0f));

    // Touch hitbox expansion.
    RectF const smallVisual{100.0f, 100.0f, 24.0f, 24.0f};
    RectF const expanded = expandTouchHitbox(smallVisual, 48.0f);
    CHECK(near(expanded.x, 88.0f));
    CHECK(near(expanded.y, 88.0f));
    CHECK(near(expanded.w, 48.0f));
    CHECK(near(expanded.h, 48.0f));

    RectF const largeVisual{10.0f, 20.0f, 80.0f, 56.0f};
    RectF const unchanged = expandTouchHitbox(largeVisual, 48.0f);
    CHECK(near(unchanged.x, 10.0f) && near(unchanged.y, 20.0f));
    CHECK(near(unchanged.w, 80.0f) && near(unchanged.h, 56.0f));

    RectF const edgeVisual{90.0f, 90.0f, 20.0f, 20.0f};
    RectF const clip{0.0f, 0.0f, 110.0f, 110.0f};
    RectF const clipped = expandTouchHitbox(edgeVisual, 48.0f, clip);
    CHECK(clipped.x >= clip.x && clipped.y >= clip.y);
    CHECK(clipped.right() <= clip.right() + 1e-3f);
    CHECK(clipped.bottom() <= clip.bottom() + 1e-3f);
    CHECK(clipped.w >= 48.0f - 1e-3f || near(clipped.w, clip.w));
}

void testFloatingPillModel() {
    // Invalid surface -> hidden.
    {
        FloatingPillInput in{};
        FloatingPillState state{};
        auto const        layout = solveFloatingPillLayout(in, state);
        CHECK(!layout.visible);
    }

    // In-world layout: top-right anchored, concentric radii, 48dp touch hitbox.
    FloatingPillInput in{};
    in.surfaceW = 1280;
    in.surfaceH = 720;
    in.dpiScale = 2.0f;
    in.safeArea = SafeAreaInsets{24.0f, 12.0f, 16.0f, 8.0f};
    in.inWorld  = true;

    FloatingPillState state{};
    auto const        first = solveFloatingPillLayout(in, state);
    CHECK(first.visible);
    CHECK(first.shouldAutoAnchor);
    CHECK(near(first.pivotX, 1.0f));
    CHECK(near(first.pivotY, 0.0f));
    CHECK(near(first.anchorX, 1280.0f - 16.0f - 12.0f * 2.0f));
    CHECK(near(first.anchorY, 12.0f + 10.0f * 2.0f));
    CHECK(near(first.padPx, 6.0f * 2.0f));
    CHECK(near(first.visualButtonHeightPx, 36.0f * 2.0f));
    CHECK(near(first.innerCornerRadiusPx, 18.0f * 2.0f));
    CHECK(near(first.outerCornerRadiusPx, first.innerCornerRadiusPx + first.padPx));
    CHECK(near(first.minTouchHitSizePx, 48.0f * 2.0f));
    CHECK(near(first.dragSlopPx, 6.0f * 2.0f));
    CHECK(near(first.clampBounds.x, 24.0f + 8.0f * 2.0f));
    CHECK(near(first.clampBounds.y, 12.0f + 8.0f * 2.0f));

    // Unchanged frame does not re-anchor.
    auto const second = solveFloatingPillLayout(in, state);
    CHECK(!second.shouldAutoAnchor);

    // Leaving world re-anchors to top-center of safe area.
    in.inWorld       = false;
    auto const third = solveFloatingPillLayout(in, state);
    CHECK(third.shouldAutoAnchor);
    CHECK(near(third.pivotX, 0.5f));
    CHECK(near(third.anchorX, 24.0f + (1280.0f - 24.0f - 16.0f) * 0.5f));

    // Register initial position and small jitter <= dragSlopPx: userMoved remains false.
    registerFloatingPillPosition(state, 500.0f, 100.0f, false, first.dragSlopPx);
    CHECK(!state.userMoved);
    registerFloatingPillPosition(state, 504.0f, 104.0f, true, first.dragSlopPx);
    CHECK(!state.userMoved);

    // Drag > dragSlopPx marks userMoved and suppresses auto-anchor on subsequent layout changes.
    registerFloatingPillPosition(state, 540.0f, 140.0f, true, first.dragSlopPx);
    CHECK(state.userMoved);
    in.inWorld        = true;
    in.surfaceW       = 1600;
    auto const fourth = solveFloatingPillLayout(in, state);
    CHECK(!fourth.shouldAutoAnchor);

    // Clamp pill rect inside safe clampBounds.
    auto const clampedMin = clampFloatingPillRect(-100.0f, -50.0f, 200.0f, 60.0f, in);
    CHECK(near(clampedMin.x, fourth.clampBounds.x));
    CHECK(near(clampedMin.y, fourth.clampBounds.y));
    CHECK(near(clampedMin.w, 200.0f) && near(clampedMin.h, 60.0f));

    auto const clampedMax = clampFloatingPillRect(5000.0f, 5000.0f, 200.0f, 60.0f, in);
    CHECK(near(clampedMax.right(), fourth.clampBounds.right()));
    CHECK(near(clampedMax.bottom(), fourth.clampBounds.bottom()));

    // Duration formatting.
    CHECK(formatFloatingPillDuration(0) == "00:00");
    CHECK(formatFloatingPillDuration(20 * 65) == "01:05");
}

} // namespace

void runThemeSpecAndPillTests() {
    gFailureCount = 0;
    testRgba8AndColorScheme();
    testThemeSpecDimensionsAndShapes();
    testFloatingPillModel();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " ThemeSpecAndPill test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
