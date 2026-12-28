#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/CompositionGuides.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/EditorCommandSpec.h"
#include "playback/core/ui/FloatingPillModel.h"
#include "playback/core/ui/HostTypes.h"
#include "playback/core/ui/RecordingHudModel.h"
#include "playback/core/ui/SettingsSchema.h"
#include "playback/core/ui/ThemeSpec.h"
#include "playback/core/ui/UiMetrics.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <unordered_set>

#include "testing/test_framework.h"

namespace playback::core::ui {
namespace {

[[nodiscard]] DisplayMetrics makeMetrics(
    float                      width,
    float                      height,
    float                      dpiScale   = 1.0f,
    InputMode inputMode = InputMode::MouseKeyboard,
    LayoutPreference           preference = LayoutPreference::Auto,
    SafeAreaInsets             safeArea   = {}
) {
    DisplayMetrics dm{};
    dm.framebufferWidth  = width;
    dm.framebufferHeight = height;
    dm.dpiScale          = dpiScale;
    dm.activeInput       = inputMode;
    dm.preference        = preference;
    dm.safeArea          = safeArea;
    return dm;
}

void expectBoxNear(guides::Box const& box, float x0, float y0, float x1, float y1) {
    EXPECT_NEAR(box.min.x, x0, 1e-3f);
    EXPECT_NEAR(box.min.y, y0, 1e-3f);
    EXPECT_NEAR(box.max.x, x1, 1e-3f);
    EXPECT_NEAR(box.max.y, y1, 1e-3f);
}

void expectModalCenteredInSafeRect(RectF const& modal, RectF const& safe) {
    EXPECT_FALSE(modal.empty());
    EXPECT_GE(modal.x, safe.x);
    EXPECT_GE(modal.y, safe.y);
    EXPECT_LE(modal.right(), safe.right());
    EXPECT_LE(modal.bottom(), safe.bottom());
    float const modalCenterX = modal.x + modal.w * 0.5f;
    float const modalCenterY = modal.y + modal.h * 0.5f;
    float const safeCenterX  = safe.x + safe.w * 0.5f;
    float const safeCenterY  = safe.y + safe.h * 0.5f;
    EXPECT_NEAR(modalCenterX, safeCenterX, 1.5f);
    EXPECT_NEAR(modalCenterY, safeCenterY, 1.5f);
}

[[nodiscard]] bool isRectInsideSafe(RectF const& inner, RectF const& safe) noexcept {
    return inner.x >= safe.x - 0.1f && inner.y >= safe.y - 0.1f && inner.right() <= safe.right() + 0.1f
        && inner.bottom() <= safe.bottom() + 0.1f;
}

TEST(AdaptiveUiCoreTest, ResolvesLayoutClassesProfilesAndFontScale) {
    EXPECT_EQ(layoutClassName(LayoutClass::Compact), "compact");
    EXPECT_EQ(layoutClassName(LayoutClass::Medium), "medium");
    EXPECT_EQ(layoutClassName(LayoutClass::Expanded), "expanded");
    EXPECT_EQ(layoutClassName(LayoutClass::Large), "large");
    EXPECT_EQ(layoutClassName(LayoutClass::ExtraLarge), "extra_large");

    // Landscape phones (height < 480dp) -> Compact / CompactTouch.
    auto const phoneHiDpi = makeMetrics(2780.0f, 1264.0f, 3.5f, InputMode::Touch);
    EXPECT_EQ(phoneHiDpi.resolveLayoutClass(), LayoutClass::Compact);
    EXPECT_EQ(phoneHiDpi.resolveProfile(), LayoutProfile::CompactTouch);
    EXPECT_EQ(phoneHiDpi.widthSizeClass(), WidthSizeClass::Medium);
    EXPECT_EQ(phoneHiDpi.heightSizeClass(), HeightSizeClass::Compact);

    auto const phone720p = makeMetrics(1280.0f, 720.0f, 2.0f, InputMode::Touch);
    EXPECT_EQ(phone720p.resolveLayoutClass(), LayoutClass::Compact);
    EXPECT_EQ(phone720p.resolveProfile(), LayoutProfile::CompactTouch);

    // Narrow PC windows -> Compact.
    EXPECT_EQ(makeMetrics(599.0f, 600.0f).resolveLayoutClass(), LayoutClass::Compact);
    EXPECT_EQ(makeMetrics(800.0f, 479.0f).resolveLayoutClass(), LayoutClass::Compact);
    EXPECT_EQ(makeMetrics(599.0f, 600.0f).widthSizeClass(), WidthSizeClass::Compact);

    // Medium / Expanded / Large / ExtraLarge.
    auto const mediumWin = makeMetrics(760.0f, 560.0f);
    EXPECT_EQ(mediumWin.resolveLayoutClass(), LayoutClass::Medium);
    EXPECT_EQ(mediumWin.resolveProfile(), LayoutProfile::Desktop);
    EXPECT_EQ(mediumWin.widthSizeClass(), WidthSizeClass::Medium);
    EXPECT_EQ(mediumWin.heightSizeClass(), HeightSizeClass::Medium);
    EXPECT_EQ(makeMetrics(600.0f, 600.0f).resolveLayoutClass(), LayoutClass::Medium);
    EXPECT_EQ(makeMetrics(839.0f, 640.0f).resolveLayoutClass(), LayoutClass::Medium);

    EXPECT_EQ(makeMetrics(840.0f, 640.0f).resolveLayoutClass(), LayoutClass::Expanded);
    EXPECT_EQ(makeMetrics(960.0f, 660.0f).resolveLayoutClass(), LayoutClass::Expanded);
    EXPECT_EQ(makeMetrics(1199.0f, 700.0f).resolveLayoutClass(), LayoutClass::Expanded);
    EXPECT_EQ(makeMetrics(960.0f, 660.0f).widthSizeClass(), WidthSizeClass::Expanded);

    EXPECT_EQ(makeMetrics(1200.0f, 700.0f).resolveLayoutClass(), LayoutClass::Large);
    EXPECT_EQ(makeMetrics(1920.0f, 1080.0f, 1.5f).resolveLayoutClass(), LayoutClass::Large);
    EXPECT_EQ(makeMetrics(1599.0f, 900.0f).resolveLayoutClass(), LayoutClass::Large);
    EXPECT_EQ(makeMetrics(1280.0f, 800.0f).widthSizeClass(), WidthSizeClass::Large);

    auto const extraLargeWin = makeMetrics(1600.0f, 900.0f);
    EXPECT_EQ(extraLargeWin.resolveLayoutClass(), LayoutClass::ExtraLarge);
    EXPECT_EQ(extraLargeWin.resolveProfile(), LayoutProfile::Desktop);
    EXPECT_EQ(makeMetrics(2560.0f, 1440.0f).resolveLayoutClass(), LayoutClass::ExtraLarge);

    // effectiveFontScale clamped to [0.85f, 1.5f].
    DisplayMetrics fontDm = makeMetrics(1600.0f, 900.0f);
    fontDm.fontScale      = 0.5f;
    EXPECT_NEAR(fontDm.effectiveFontScale(), 0.85f, 1e-2f);
    fontDm.fontScale = 1.2f;
    EXPECT_NEAR(fontDm.effectiveFontScale(), 1.2f, 1e-2f);
    fontDm.fontScale = 2.5f;
    EXPECT_NEAR(fontDm.effectiveFontScale(), 1.5f, 1e-2f);

    // Explicit LayoutPreference overrides.
    auto const forcedCompact = makeMetrics(
        1920.0f,
        1080.0f,
        1.0f,
        InputMode::MouseKeyboard,
        LayoutPreference::ForceCompactTouch
    );
    EXPECT_EQ(forcedCompact.resolveLayoutClass(), LayoutClass::Compact);
    EXPECT_EQ(forcedCompact.resolveProfile(), LayoutProfile::CompactTouch);

    auto const forcedDesktopSmall =
        makeMetrics(600.0f, 400.0f, 1.0f, InputMode::Touch, LayoutPreference::ForceDesktop);
    EXPECT_EQ(forcedDesktopSmall.resolveLayoutClass(), LayoutClass::Expanded);
    EXPECT_EQ(forcedDesktopSmall.resolveProfile(), LayoutProfile::Desktop);
}

TEST(AdaptiveUiCoreTest, AppliesHysteresisDeadbandsAcrossLayoutTierBoundaries) {
    auto const forcedCompact = makeMetrics(
        1920.0f,
        1080.0f,
        1.0f,
        InputMode::MouseKeyboard,
        LayoutPreference::ForceCompactTouch
    );

    EXPECT_EQ(resolveLayoutClassWithHysteresis(makeMetrics(960.0f, 660.0f), std::nullopt), LayoutClass::Expanded);
    EXPECT_EQ(
        resolveLayoutClassWithHysteresis(makeMetrics(800.0f, 495.0f), LayoutClass::Compact),
        LayoutClass::Compact
    );
    EXPECT_EQ(resolveLayoutClassWithHysteresis(makeMetrics(800.0f, 505.0f), LayoutClass::Compact), LayoutClass::Medium);
    EXPECT_EQ(resolveLayoutClassWithHysteresis(makeMetrics(800.0f, 465.0f), LayoutClass::Medium), LayoutClass::Medium);
    EXPECT_EQ(resolveLayoutClassWithHysteresis(makeMetrics(800.0f, 455.0f), LayoutClass::Medium), LayoutClass::Compact);
    EXPECT_EQ(resolveLayoutClassWithHysteresis(makeMetrics(855.0f, 660.0f), LayoutClass::Medium), LayoutClass::Medium);
    EXPECT_EQ(
        resolveLayoutClassWithHysteresis(makeMetrics(865.0f, 660.0f), LayoutClass::Medium),
        LayoutClass::Expanded
    );
    EXPECT_EQ(
        resolveLayoutClassWithHysteresis(makeMetrics(1215.0f, 740.0f), LayoutClass::Expanded),
        LayoutClass::Expanded
    );
    EXPECT_EQ(
        resolveLayoutClassWithHysteresis(makeMetrics(1225.0f, 740.0f), LayoutClass::Expanded),
        LayoutClass::Large
    );
    EXPECT_EQ(resolveLayoutClassWithHysteresis(makeMetrics(1615.0f, 900.0f), LayoutClass::Large), LayoutClass::Large);
    EXPECT_EQ(
        resolveLayoutClassWithHysteresis(makeMetrics(1625.0f, 900.0f), LayoutClass::Large),
        LayoutClass::ExtraLarge
    );
    EXPECT_EQ(resolveLayoutClassWithHysteresis(forcedCompact, LayoutClass::Expanded), LayoutClass::Compact);
}

TEST(AdaptiveUiCoreTest, ComputesSafeRectAndCenteredAspectRect) {
    auto const normal = computeSafeRect(makeMetrics(
        1920.0f,
        1080.0f,
        1.0f,
        InputMode::MouseKeyboard,
        LayoutPreference::Auto,
        {48.0f, 24.0f, 32.0f, 16.0f}
    ));
    EXPECT_NEAR(normal.x, 48.0f, 1e-2f);
    EXPECT_NEAR(normal.y, 24.0f, 1e-2f);
    EXPECT_NEAR(normal.w, 1840.0f, 1e-2f);
    EXPECT_NEAR(normal.h, 1040.0f, 1e-2f);

    auto const overlap = computeSafeRect(makeMetrics(
        800.0f,
        600.0f,
        1.0f,
        InputMode::MouseKeyboard,
        LayoutPreference::Auto,
        {500.0f, 400.0f, 500.0f, 400.0f}
    ));
    EXPECT_TRUE(overlap.empty());
    EXPECT_TRUE(computeSafeRect(makeMetrics(-100.0f, 0.0f)).empty());

    RectF const phoneBounds{0.0f, 0.0f, 2780.0f, 1264.0f};
    RectF const frame16x9 = computeCenteredAspectRect(phoneBounds, 16.0f / 9.0f);
    EXPECT_NEAR(frame16x9.y, 0.0f, 1e-2f);
    EXPECT_NEAR(frame16x9.h, 1264.0f, 1e-2f);
    EXPECT_NEAR(frame16x9.w / frame16x9.h, 16.0f / 9.0f, 1e-3f);
    EXPECT_NEAR(frame16x9.x, (2780.0f - frame16x9.w) * 0.5f, 1e-2f);

    RectF const tallBounds{10.0f, 20.0f, 800.0f, 600.0f};
    RectF const letterboxed = computeCenteredAspectRect(tallBounds, 16.0f / 9.0f);
    EXPECT_NEAR(letterboxed.x, 10.0f, 1e-2f);
    EXPECT_NEAR(letterboxed.w, 800.0f, 1e-2f);
    EXPECT_NEAR(letterboxed.h, 450.0f, 1e-2f);
    EXPECT_TRUE(computeCenteredAspectRect(RectF{}, 16.0f / 9.0f).empty());
    EXPECT_TRUE(computeCenteredAspectRect(phoneBounds, 0.0f).empty());
    EXPECT_TRUE(computeCenteredAspectRect(phoneBounds, std::numeric_limits<float>::quiet_NaN()).empty());
}

TEST(AdaptiveUiCoreTest, SolvesListLayoutForExtraLargeAndCompactPortrait) {
    {
        auto const      dm = makeMetrics(1920.0f, 1080.0f);
        ListLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.detailOpen     = false;

        auto const closed = solveListLayout(in);
        EXPECT_EQ(closed.layoutClass, LayoutClass::ExtraLarge);
        EXPECT_FALSE(closed.fullBleed);
        EXPECT_FALSE(closed.compactTopBar);
        EXPECT_LE(closed.gridRect.w, 1440.0f + 0.1f);
        EXPECT_EQ(closed.gridColumns, 4);
        EXPECT_EQ(closed.detailPresentation, SurfacePresentation::Hidden);

        in.detailOpen   = true;
        auto const open = solveListLayout(in);
        EXPECT_EQ(open.detailPresentation, SurfacePresentation::ModalDialog);
        expectModalCenteredInSafeRect(open.detailRect, open.safeRect);
    }
    {
        SafeAreaInsets const insets{44.0f, 28.0f, 16.0f, 24.0f};
        auto const           dm =
            makeMetrics(720.0f, 1280.0f, 2.0f, InputMode::Touch, LayoutPreference::Auto, insets);
        ListLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.detailOpen     = true;

        auto const sol = solveListLayout(in);
        EXPECT_EQ(sol.layoutClass, LayoutClass::Compact);
        EXPECT_EQ(sol.detailPresentation, SurfacePresentation::BottomSheet);
        EXPECT_GE(sol.detailRect.x, sol.safeRect.x - 0.1f);
        EXPECT_LE(sol.detailRect.right(), sol.safeRect.right() + 0.1f);
        EXPECT_LE(sol.detailRect.bottom(), sol.safeRect.bottom() + 0.1f);
    }
    {
        auto const      dm = makeMetrics(1280.0f, 720.0f, 2.0f, InputMode::Touch);
        ListLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.detailOpen     = true;

        auto const sol = solveListLayout(in);
        EXPECT_EQ(sol.layoutClass, LayoutClass::Compact);
        EXPECT_TRUE(sol.fullBleed);
        EXPECT_NEAR(sol.gridRect.w, sol.safeRect.w, 1e-2f);
        EXPECT_EQ(sol.gridColumns, 3);
        EXPECT_EQ(sol.detailPresentation, SurfacePresentation::ModalDialog);
        expectModalCenteredInSafeRect(sol.detailRect, sol.safeRect);
    }
}

TEST(AdaptiveUiCoreTest, SolvesEditorLayoutAcrossExtraLargeMediumAndCompactTiers) {
    {
        auto const        dm = makeMetrics(1600.0f, 900.0f);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.inspectorOpen  = true;

        auto const sol = solveEditorLayout(in);
        EXPECT_EQ(sol.layoutClass, LayoutClass::ExtraLarge);
        EXPECT_TRUE(sol.showMenuBar);
        EXPECT_FALSE(sol.showStatusBar);
        EXPECT_TRUE(sol.statusBarRect.empty());
        EXPECT_FALSE(sol.showInspectorRail);
        EXPECT_TRUE(sol.inspectorRailRect.empty());
        EXPECT_FALSE(sol.showVirtualCameraRig);
        EXPECT_EQ(sol.inspectorPresentation, SurfacePresentation::DockedPane);
        EXPECT_EQ(sol.timelinePresentation, SurfacePresentation::DockedPane);
        EXPECT_NEAR(sol.timelineRect.w, sol.safeRect.w, 1e-2f);
        EXPECT_NEAR(sol.timelineRect.bottom(), sol.safeRect.bottom(), 1e-2f);
        EXPECT_FALSE(sol.transportBarRect.empty());
        EXPECT_NEAR(sol.transportBarRect.x, sol.viewportRect.x, 1e-2f);
        EXPECT_NEAR(sol.transportBarRect.w, sol.viewportRect.w, 1e-2f);
        EXPECT_NEAR(sol.transportBarRect.bottom(), sol.inspectorRect.bottom(), 1e-2f);
        EXPECT_NEAR(sol.viewportRect.w + sol.inspectorRect.w, sol.safeRect.w, 1e-2f);
        EXPECT_NEAR(
            sol.topChromeRect.h + sol.viewportRect.h + sol.transportBarRect.h + sol.timelineRect.h,
            sol.safeRect.h,
            1e-2f
        );
    }
    {
        auto const        dm = makeMetrics(760.0f, 640.0f);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.inspectorOpen  = true;

        auto const open = solveEditorLayout(in);
        EXPECT_EQ(open.layoutClass, LayoutClass::Medium);
        EXPECT_EQ(open.timelineTrackLimit, 2);
        EXPECT_EQ(open.inspectorPresentation, SurfacePresentation::OverlayDrawer);
        EXPECT_NEAR(open.inspectorRect.w, 310.0f, 1e-2f);
        EXPECT_NEAR(open.viewportRect.w, open.safeRect.w, 1e-2f);
    }
    {
        SafeAreaInsets const insets{44.0f, 28.0f, 16.0f, 24.0f};
        auto const           dm =
            makeMetrics(1280.0f, 720.0f, 2.0f, InputMode::Touch, LayoutPreference::Auto, insets);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.inspectorOpen  = true;
        in.jogWheelOpen   = true;

        auto const sol = solveEditorLayout(in);
        EXPECT_EQ(sol.layoutClass, LayoutClass::Compact);
        EXPECT_FALSE(sol.useFixedCenterPlayhead);
        EXPECT_EQ(sol.inspectorPresentation, SurfacePresentation::SideSheet);
        EXPECT_FALSE(sol.hideNativeMovementControls);
        EXPECT_EQ(sol.showVirtualCameraRig, in.uiMetrics.showVirtualJoystick);
        EXPECT_TRUE(sol.jogWheelRect.empty());
        EXPECT_TRUE(sol.contextStripRect.empty());
        EXPECT_NEAR(sol.nativeTopExclusionRect.x, 528.0f, 1e-2f);
        EXPECT_NEAR(sol.nativeTopExclusionRect.y, 0.0f, 1e-2f);
        EXPECT_NEAR(sol.nativeTopExclusionRect.w, 224.0f, 1e-2f);
        EXPECT_NEAR(sol.nativeTopExclusionRect.h, 96.0f, 1e-2f);
        EXPECT_LT(sol.topChromeRect.right(), 528.0f);
        EXPECT_TRUE(isRectInsideSafe(sol.topChromeRect, sol.safeRect));
        EXPECT_TRUE(isRectInsideSafe(sol.inspectorRect, sol.safeRect));
        EXPECT_TRUE(isRectInsideSafe(sol.timelineRect, sol.safeRect));

        in.inspectorOpen    = false;
        in.multiTrackOpen   = true;
        auto const solMulti = solveEditorLayout(in);
        EXPECT_EQ(solMulti.timelinePresentation, SurfacePresentation::BottomSheet);
        EXPECT_EQ(solMulti.timelineTrackLimit, 3);
        EXPECT_TRUE(solMulti.showOverviewMinimap);
        EXPECT_FALSE(solMulti.hideNativeMovementControls);
        EXPECT_EQ(solMulti.showVirtualCameraRig, in.uiMetrics.showVirtualJoystick);
        EXPECT_TRUE(isRectInsideSafe(solMulti.timelineRect, solMulti.safeRect));

        in.uiMetrics.showVirtualJoystick = true;
        in.inspectorOpen                 = true;
        auto const combined              = solveEditorLayout(in);
        EXPECT_FALSE(combined.hideNativeMovementControls);
        EXPECT_TRUE(combined.showVirtualCameraRig);

        in.inspectorOpen    = false;
        in.multiTrackOpen   = false;
        in.modalOpen        = true;
        auto const solModal = solveEditorLayout(in);
        EXPECT_TRUE(solModal.hideNativeMovementControls);
        EXPECT_FALSE(solModal.showVirtualCameraRig);

        in.modalOpen         = false;
        in.tickInputOpen     = true;
        auto const tickInput = solveEditorLayout(in);
        EXPECT_TRUE(tickInput.hideNativeMovementControls);
        EXPECT_FALSE(tickInput.showVirtualCameraRig);

        in.tickInputOpen    = false;
        in.focusCleanMode   = true;
        auto const cleanSol = solveEditorLayout(in);
        EXPECT_EQ(cleanSol.timelinePresentation, SurfacePresentation::Hidden);
        EXPECT_TRUE(cleanSol.timelineRect.empty());
        EXPECT_FALSE(cleanSol.showVirtualCameraRig);
    }
    {
        auto const        dm = makeMetrics(1280.0f, 720.0f, 2.0f, InputMode::Touch);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.multiTrackOpen = true;

        auto const sol = solveEditorLayout(in);
        EXPECT_EQ(sol.layoutClass, LayoutClass::Compact);
        EXPECT_EQ(sol.timelinePresentation, SurfacePresentation::BottomSheet);
        EXPECT_TRUE(sol.showOverviewMinimap);
        EXPECT_FALSE(sol.hideNativeMovementControls);
        EXPECT_NEAR(sol.timelineRect.y, 336.0f, 1e-2f);
        EXPECT_NEAR(sol.timelineRect.h, 360.0f, 1e-2f);
    }
}

TEST(AdaptiveUiCoreTest, BuildsCompositionGuideGeometryAcrossAspectRatios) {
    guides::Box const tall{
        {0.0f,   0.0f  },
        {320.0f, 400.0f}
    };
    expectBoxNear(guides::fitAspect(tall, 16.0f / 9.0f), 0.0f, 110.0f, 320.0f, 290.0f);

    guides::Box const wide{
        {100.0f, 50.0f },
        {500.0f, 250.0f}
    };
    expectBoxNear(guides::fitAspect(wide, 1.0f), 200.0f, 50.0f, 400.0f, 250.0f);
    expectBoxNear(guides::fitAspect(wide, 2.0f), 100.0f, 50.0f, 500.0f, 250.0f);

    auto const emptyGeom = guides::buildGuides(tall, {});
    EXPECT_TRUE(emptyGeom.lines.empty());
    EXPECT_TRUE(emptyGeom.frames.empty());
    EXPECT_FALSE(guides::GuideSet{}.any());
    EXPECT_TRUE(guides::buildGuides(guides::Box{}, {true, true, true}).lines.empty());

    // Thirds inside letterboxed frame.
    guides::Box const letterFrame = guides::fitAspect(tall, 16.0f / 9.0f);
    auto const        thirdsGeom  = guides::buildGuides(letterFrame, {.thirds = true});
    ASSERT_EQ(thirdsGeom.lines.size(), 4u);
    EXPECT_TRUE(thirdsGeom.frames.empty());
    EXPECT_NEAR(thirdsGeom.lines[0].a.x, 320.0f / 3.0f, 1e-3f);
    EXPECT_NEAR(thirdsGeom.lines[0].a.y, 110.0f, 1e-3f);
    EXPECT_NEAR(thirdsGeom.lines[0].b.y, 290.0f, 1e-3f);
    EXPECT_NEAR(thirdsGeom.lines[1].a.y, 170.0f, 1e-3f);
    EXPECT_NEAR(thirdsGeom.lines[2].a.x, 640.0f / 3.0f, 1e-3f);
    EXPECT_NEAR(thirdsGeom.lines[3].a.y, 230.0f, 1e-3f);

    // Centre cross in pillarboxed frame.
    guides::Box const pillarFrame = guides::fitAspect(wide, 1.0f);
    auto const        centreGeom  = guides::buildGuides(pillarFrame, {.centre = true});
    ASSERT_EQ(centreGeom.lines.size(), 2u);
    float const arm = 200.0f * guides::kCentreArm;
    EXPECT_NEAR(centreGeom.lines[0].a.x, 300.0f - arm, 1e-3f);
    EXPECT_NEAR(centreGeom.lines[0].b.x, 300.0f + arm, 1e-3f);
    EXPECT_NEAR(centreGeom.lines[0].a.y, 150.0f, 1e-3f);
    EXPECT_NEAR(centreGeom.lines[1].a.x, 300.0f, 1e-3f);
    EXPECT_NEAR(centreGeom.lines[1].a.y, 150.0f - arm, 1e-3f);
    EXPECT_NEAR(centreGeom.lines[1].b.y, 150.0f + arm, 1e-3f);

    // Safe frames + combined guides.
    guides::Box const safeFrame{
        {10.0f,  20.0f },
        {210.0f, 120.0f}
    };
    auto const safeGeom = guides::buildGuides(safeFrame, {.safe = true});
    EXPECT_TRUE(safeGeom.lines.empty());
    ASSERT_EQ(safeGeom.frames.size(), 2u);
    expectBoxNear(safeGeom.frames[0], 20.0f, 25.0f, 200.0f, 115.0f);
    expectBoxNear(safeGeom.frames[1], 30.0f, 30.0f, 190.0f, 110.0f);

    guides::Box const allFrame{
        {0.0f,   0.0f },
        {160.0f, 90.0f}
    };
    auto const allGeom = guides::buildGuides(allFrame, {true, true, true});
    EXPECT_EQ(allGeom.lines.size(), 6u);
    EXPECT_EQ(allGeom.frames.size(), 2u);
}

TEST(AdaptiveUiCoreTest, BlendsColorsAndResolvesThemeSpecDimensionsAndShapes) {
    Rgba8 const c{0x12, 0x34, 0x56, 0x78};
    EXPECT_EQ(c.toAbgr32(), 0x78563412u);

    Rgba8 const opaque{10, 20, 30, 255};
    EXPECT_EQ(opaque.withAlpha(0.0f).a, 0u);
    EXPECT_EQ(opaque.withAlpha(1.0f).a, 255u);
    auto const half = opaque.withAlpha(0.5f);
    EXPECT_GE(half.a, 127u);
    EXPECT_LE(half.a, 128u);

    Rgba8 const red{255, 0, 0, 255};
    Rgba8 const blue{0, 0, 255, 255};
    EXPECT_EQ(Rgba8::blendOver(red, blue, 0.0f).b, 255u);
    EXPECT_EQ(Rgba8::blendOver(red, blue, 1.0f).r, 255u);

    ColorScheme const scheme = obsidianDarkColorScheme();
    EXPECT_EQ(scheme.primary, (Rgba8{0x25, 0x63, 0xeb, 0xff}));
    EXPECT_EQ(scheme.onPrimary, (Rgba8{0xf8, 0xfa, 0xfc, 0xff}));
    EXPECT_EQ(scheme.primaryContainer, (Rgba8{0x1d, 0x3b, 0x6e, 0xff}));
    EXPECT_EQ(scheme.onPrimaryContainer, (Rgba8{0xdb, 0xea, 0xfe, 0xff}));
    EXPECT_EQ(scheme.secondary, (Rgba8{0x60, 0xa5, 0xfa, 0xff}));
    EXPECT_EQ(scheme.onSecondary, (Rgba8{0x0d, 0x0f, 0x13, 0xff}));
    EXPECT_EQ(scheme.warningContainer, (Rgba8{0x3d, 0x29, 0x0e, 0xff}));
    EXPECT_EQ(scheme.onWarningContainer, (Rgba8{0xf6, 0xc1, 0x67, 0xff}));
    EXPECT_EQ(scheme.success, (Rgba8{0x66, 0xc8, 0x7a, 0xff}));
    EXPECT_EQ(scheme.onSuccess, (Rgba8{0x0d, 0x0f, 0x13, 0xff}));
    EXPECT_EQ(scheme.playheadWhite, (Rgba8{0xf8, 0xfa, 0xfc, 0xff}));
    EXPECT_EQ(scheme.selectionGold, (Rgba8{0xff, 0xd2, 0x3c, 0xff}));
    EXPECT_EQ(scheme.exportRangeGold, (Rgba8{0xf2, 0xb6, 0x32, 0xff}));
    EXPECT_EQ(scheme.gapWarningAmber, (Rgba8{0xf5, 0x9e, 0x0b, 0xff}));
    EXPECT_EQ(scheme.cameraTrackBlue, (Rgba8{0x3b, 0x82, 0xf6, 0xff}));
    EXPECT_EQ(scheme.audioTrackEmerald, (Rgba8{0x34, 0xd3, 0x99, 0xff}));
    EXPECT_EQ(scheme.surfaceColor(SurfaceRole::Lowest).toAbgr32(), scheme.surfaceContainerLowest.toAbgr32());
    EXPECT_EQ(scheme.surfaceColor(SurfaceRole::Highest).toAbgr32(), scheme.surfaceContainerHighest.toAbgr32());
    EXPECT_NE(
        scheme.surfaceColor(SurfaceRole::Lowest).toAbgr32(),
        scheme.surfaceColor(SurfaceRole::Highest).toAbgr32()
    );

    auto const base = scheme.surfaceColor(SurfaceRole::Default);
    EXPECT_EQ(scheme.applyInteractionState(base, scheme.primary, InteractionState::None).toAbgr32(), base.toAbgr32());
    EXPECT_NE(scheme.applyInteractionState(base, scheme.primary, InteractionState::Hover).toAbgr32(), base.toAbgr32());
    EXPECT_NE(
        scheme.applyInteractionState(base, scheme.primary, InteractionState::Pressed).toAbgr32(),
        base.toAbgr32()
    );

    // Touch vs Desktop ThemeSpec dimensions.
    {
        DisplayMetrics dm = makeMetrics(2780.0f, 1264.0f, 3.5f, InputMode::Touch);
        dm.fontScale      = 1.25f;
        auto const spec   = buildThemeSpec(buildUiMetrics(dm, 1.0f));
        EXPECT_TRUE(spec.touch);
        EXPECT_EQ(spec.density, Density::Touch);
        EXPECT_NEAR(spec.dp, 3.5f, 1e-2f);
        EXPECT_NEAR(spec.dimens.buttonHeight(ButtonSize::Xs), 32.0f * spec.dp, 1e-2f);
        EXPECT_NEAR(spec.dimens.buttonHeight(ButtonSize::Lg), 48.0f * spec.dp, 1e-2f);
    }
    {
        DisplayMetrics const dm   = makeMetrics(1600.0f, 900.0f, 1.0f, InputMode::MouseKeyboard);
        auto const           spec = buildThemeSpec(buildUiMetrics(dm, 1.25f));
        EXPECT_FALSE(spec.touch);
        EXPECT_NEAR(spec.dimens.buttonHeight(ButtonSize::Xs), 24.0f * spec.scale, 1e-2f);
        EXPECT_NEAR(spec.dimens.buttonHeight(ButtonSize::Lg), 40.0f * spec.scale, 1e-2f);
    }

    // Concentric radii, shape roles, touch hitbox expansion.
    EXPECT_NEAR(concentricInnerRadius(24.0f, 6.0f), 18.0f, 1e-2f);
    EXPECT_NEAR(concentricOuterRadius(18.0f, 6.0f), 24.0f, 1e-2f);
    EXPECT_NEAR(resolveShapeRadius(ShapeRole::Pill, 36.0f, 1.0f), 18.0f, 1e-2f);
    RectF const expanded = expandTouchHitbox(RectF{100.0f, 100.0f, 24.0f, 24.0f}, 48.0f);
    EXPECT_NEAR(expanded.x, 88.0f, 1e-2f);
    EXPECT_NEAR(expanded.w, 48.0f, 1e-2f);
}

TEST(AdaptiveUiCoreTest, FallbackPillRequiresMissingNativeUiAndUnobstructedControls) {
    EXPECT_TRUE(fallbackPillAllowed({.nativeUiAvailable = false}));
    EXPECT_FALSE(fallbackPillAllowed({.nativeUiAvailable = true}));
    EXPECT_FALSE(fallbackPillAllowed({.recordControlsEnabled = false}));
    EXPECT_FALSE(fallbackPillAllowed({.blocked = true}));
    EXPECT_FALSE(fallbackPillAllowed({.browserOpen = true}));
    EXPECT_FALSE(fallbackPillAllowed({.editorOpen = true}));
    EXPECT_FALSE(fallbackPillAllowed({.loadingScreenVisible = true}));
    EXPECT_FALSE(fallbackPillAllowed({.dialogVisible = true}));
    EXPECT_FALSE(fallbackPillAllowed({.thumbnailPending = true}));
}

TEST(AdaptiveUiCoreTest, ReanchorsTopRightPillWhenMeasuredWidthGrows) {
    FloatingPillState state{};
    FloatingPillInput input{.surfaceW = 1280, .surfaceH = 720, .dpiScale = 2.0f, .inWorld = true, .measuredWidthPx = 96.0f};
    input.safeArea.right = 16.0f;
    auto const narrow = solveFloatingPillLayout(input, state);
    EXPECT_FALSE(solveFloatingPillLayout(input, state).shouldAutoAnchor);

    registerFloatingPillPosition(state, narrow.anchorX, narrow.anchorY, false, narrow.dragSlopPx, 480.0f);
    input.measuredWidthPx = state.renderedWidth;
    auto const wide = solveFloatingPillLayout(input, state);
    EXPECT_TRUE(wide.shouldAutoAnchor);
    EXPECT_EQ(wide.pivotX, 0.0f);
    EXPECT_LT(wide.anchorX, narrow.anchorX);
    EXPECT_LE(wide.anchorX + input.measuredWidthPx, input.surfaceW - input.safeArea.right - 12.0f * input.dpiScale);
    EXPECT_FALSE(solveFloatingPillLayout(input, state).shouldAutoAnchor);
    input.measuredWidthPx += 0.5f;
    EXPECT_FALSE(solveFloatingPillLayout(input, state).shouldAutoAnchor);
    state.userMoved = true;
    input.measuredWidthPx += 100.0f;
    EXPECT_FALSE(solveFloatingPillLayout(input, state).shouldAutoAnchor);
}

TEST(AdaptiveUiCoreTest, SolvesFloatingPillLayoutAndFormatsDuration) {
    FloatingPillInput pillIn{};
    FloatingPillState pillState{};
    EXPECT_FALSE(solveFloatingPillLayout(pillIn, pillState).visible);

    pillIn.surfaceW = 1280;
    pillIn.surfaceH = 720;
    pillIn.dpiScale = 2.0f;
    pillIn.safeArea = SafeAreaInsets{24.0f, 12.0f, 16.0f, 8.0f};
    pillIn.inWorld  = true;

    auto const first = solveFloatingPillLayout(pillIn, pillState);
    EXPECT_TRUE(first.visible);
    EXPECT_TRUE(first.shouldAutoAnchor);
    EXPECT_NEAR(first.pivotX, 1.0f, 1e-2f);
    EXPECT_NEAR(first.outerCornerRadiusPx, first.innerCornerRadiusPx + first.padPx, 1e-2f);
    EXPECT_FALSE(solveFloatingPillLayout(pillIn, pillState).shouldAutoAnchor);

    pillIn.inWorld   = false;
    auto const third = solveFloatingPillLayout(pillIn, pillState);
    EXPECT_TRUE(third.shouldAutoAnchor);
    EXPECT_NEAR(third.pivotX, 0.5f, 1e-2f);

    registerFloatingPillPosition(pillState, 500.0f, 100.0f, false, first.dragSlopPx);
    EXPECT_FALSE(pillState.userMoved);
    registerFloatingPillPosition(pillState, 540.0f, 140.0f, true, first.dragSlopPx);
    EXPECT_TRUE(pillState.userMoved);
    pillIn.inWorld  = true;
    pillIn.surfaceW = 1600;
    EXPECT_FALSE(solveFloatingPillLayout(pillIn, pillState).shouldAutoAnchor);

    EXPECT_EQ(formatFloatingPillDuration(0), "00:00");
    EXPECT_EQ(formatFloatingPillDuration(20 * 65), "01:05");
}

TEST(AdaptiveUiCoreTest, MapsPreferenceFilesAndLimitsLegacyFallbackToEditorLayout) {
    using File = game::PreferenceFile;
    constexpr auto unknown = static_cast<File>(255);
    EXPECT_EQ(preferenceFileName(File::EditorLayout), "editor-layout.json");
    EXPECT_EQ(preferenceFileName(File::RecordingIndicator), "recording-indicator.json");
    EXPECT_EQ(preferenceFileName(File::Replay), "replay.json");
    EXPECT_EQ(preferenceFileName(File::Config), "config.json");
    EXPECT_EQ(preferenceFileName(unknown), "");

    EXPECT_TRUE(usesLegacyModRootFallback(File::EditorLayout));
    EXPECT_FALSE(usesLegacyModRootFallback(File::RecordingIndicator));
    EXPECT_FALSE(usesLegacyModRootFallback(File::Replay));
    EXPECT_FALSE(usesLegacyModRootFallback(File::Config));
    EXPECT_FALSE(usesLegacyModRootFallback(unknown));
}

TEST(AdaptiveUiCoreTest, DefaultsAndNormalizesLocaleTags) {
    EXPECT_EQ(normalizeLocaleTag(""), "en_US");
    EXPECT_EQ(normalizeLocaleTag("zh-CN"), "zh_CN");
    EXPECT_EQ(normalizeLocaleTag("zh_CN"), "zh_CN");
}

TEST(AdaptiveUiCoreTest, ValidatesRecordingHudModelEditorCommandsAndSettingsSchema) {
    // RecordingHudModel
    EXPECT_EQ(computeRecordUiState(true, false, false), RecordUiState::Hidden);
    EXPECT_EQ(computeRecordUiState(true, true, false), RecordUiState::Hidden);
    EXPECT_EQ(computeRecordUiState(false, false, false), RecordUiState::Idle);
    EXPECT_EQ(computeRecordUiState(false, true, false), RecordUiState::Recording);
    EXPECT_EQ(computeRecordUiState(false, true, true), RecordUiState::Paused);

    EXPECT_FALSE(isRecordingIndicatorVisible(RecordUiState::Idle, RecordingIndicatorPosition::TopRight));
    EXPECT_TRUE(isRecordingIndicatorVisible(RecordUiState::Recording, RecordingIndicatorPosition::TopRight));
    EXPECT_TRUE(isRecordingIndicatorVisible(RecordUiState::Paused, RecordingIndicatorPosition::TopLeft));
    EXPECT_FALSE(isRecordingIndicatorVisible(RecordUiState::Recording, RecordingIndicatorPosition::Hidden));
    EXPECT_FALSE(isRecordingIndicatorVisible(RecordUiState::Recording, RecordingIndicatorPosition::TopRight, true));
    EXPECT_TRUE(isRecordingIndicatorVisibleAt(
        RecordUiState::Recording,
        RecordingIndicatorPosition::TopRight,
        RecordingIndicatorPosition::TopRight
    ));
    EXPECT_FALSE(isRecordingIndicatorVisibleAt(
        RecordUiState::Recording,
        RecordingIndicatorPosition::TopRight,
        RecordingIndicatorPosition::TopLeft
    ));
    EXPECT_EQ(formatRecordedDuration(-10), "00:00");
    EXPECT_EQ(formatRecordedDuration(125), "00:06");
    EXPECT_EQ(formatRecordedDuration(3661 * 20), "1:01:01");
    EXPECT_EQ(computeRecordingHudSignature(RecordUiState::Idle, RecordingIndicatorPosition::TopRight, 100), 0);
    int64_t const sigRec =
        computeRecordingHudSignature(RecordUiState::Recording, RecordingIndicatorPosition::TopRight, 40);
    int64_t const sigPause =
        computeRecordingHudSignature(RecordUiState::Paused, RecordingIndicatorPosition::TopRight, 40);
    EXPECT_GT(sigRec, 0);
    EXPECT_GT(sigPause, 0);
    EXPECT_NE(sigRec, sigPause);

    // EditorCommandSpec
    auto const globalCmds = contextStripCommands(ContextStripMode::Global);
    ASSERT_EQ(globalCmds.size(), 5u);
    EXPECT_EQ(globalCmds[0], EditorCommandId::AddKeyframe);
    EXPECT_EQ(globalCmds[4], EditorCommandId::MoreMenu);

    auto const kfCmds = contextStripCommands(ContextStripMode::KeyframeSelected);
    ASSERT_EQ(kfCmds.size(), 5u);
    EXPECT_EQ(kfCmds[0], EditorCommandId::UpdatePose);
    EXPECT_EQ(kfCmds[4], EditorCommandId::Delete);

    auto const clipCmds = contextStripCommands(ContextStripMode::ClipSelected);
    ASSERT_EQ(clipCmds.size(), 5u);
    EXPECT_EQ(clipCmds[0], EditorCommandId::SplitClip);
    EXPECT_EQ(clipCmds[4], EditorCommandId::Delete);

    EXPECT_FALSE(contextStripModeName(ContextStripMode::Global).empty());
    EXPECT_FALSE(contextStripModeName(ContextStripMode::KeyframeSelected).empty());
    EXPECT_FALSE(contextStripModeName(ContextStripMode::ClipSelected).empty());
    for (auto const cmd : globalCmds) {
        EXPECT_FALSE(editorCommandName(cmd).empty());
    }

    // SettingsSchema invariants
    auto const& schema = playbackSettingsSchema();
    EXPECT_EQ(schema.size(), 12u);
    std::unordered_set<std::string_view> seenIds;
    for (auto const& desc : schema) {
        EXPECT_FALSE(desc.id.empty());
        EXPECT_FALSE(desc.labelKey.empty());
        EXPECT_FALSE(desc.descriptionKey.empty());
        EXPECT_TRUE(seenIds.insert(desc.id).second);
        if (desc.kind == SettingControlKind::Choice) {
            EXPECT_GE(desc.choices.size(), 2u);
            for (auto const& choice : desc.choices) {
                EXPECT_FALSE(choice.value.empty());
                EXPECT_FALSE(choice.labelKey.empty());
            }
        } else if (desc.kind == SettingControlKind::IntSlider || desc.kind == SettingControlKind::FloatSlider) {
            EXPECT_LT(desc.minValue, desc.maxValue);
            EXPECT_GT(desc.step, 0.0f);
        }
    }
}

} // namespace
} // namespace playback::core::ui
