#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/EditorCommandSpec.h"
#include "playback/core/ui/TouchDisambiguator.h"
#include "playback/core/ui/UiMetrics.h"
#include "playback/state/EditorLayoutStore.h"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <tuple>

namespace {

using namespace playback::core::ui;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) {
        return;
    }
    std::cerr << "FAIL AdaptiveLayoutSolverTests line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

bool near(float a, float b, float eps = 1e-2f) { return std::fabs(a - b) <= eps; }

#define CHECK(cond) check((cond), #cond, __LINE__)

DisplayMetrics makeMetrics(
    float                      width,
    float                      height,
    float                      dpiScale   = 1.0f,
    playback::ports::InputMode inputMode  = playback::ports::InputMode::MouseKeyboard,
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

void testLayoutClassAndProfileResolution() {
    CHECK(layoutClassName(LayoutClass::Compact) == "compact");
    CHECK(layoutClassName(LayoutClass::Medium) == "medium");
    CHECK(layoutClassName(LayoutClass::Expanded) == "expanded");
    CHECK(layoutClassName(LayoutClass::Large) == "large");
    CHECK(layoutClassName(LayoutClass::ExtraLarge) == "extra_large");

    // Landscape phones (height < 480dp) -> Compact / CompactTouch.
    auto const phoneHiDpi = makeMetrics(2780.0f, 1264.0f, 3.5f, playback::ports::InputMode::Touch);
    CHECK(phoneHiDpi.resolveLayoutClass() == LayoutClass::Compact);
    CHECK(phoneHiDpi.resolveProfile() == LayoutProfile::CompactTouch);
    CHECK(phoneHiDpi.widthSizeClass() == WidthSizeClass::Medium);
    CHECK(phoneHiDpi.heightSizeClass() == HeightSizeClass::Compact);

    auto const phone720p = makeMetrics(1280.0f, 720.0f, 2.0f, playback::ports::InputMode::Touch);
    CHECK(phone720p.resolveLayoutClass() == LayoutClass::Compact);
    CHECK(phone720p.resolveProfile() == LayoutProfile::CompactTouch);

    // Narrow PC windows (w < 600dp or h < 480dp) -> Compact / CompactTouch.
    CHECK(makeMetrics(599.0f, 600.0f).resolveLayoutClass() == LayoutClass::Compact);
    CHECK(makeMetrics(800.0f, 479.0f).resolveLayoutClass() == LayoutClass::Compact);
    CHECK(makeMetrics(599.0f, 600.0f).widthSizeClass() == WidthSizeClass::Compact);

    // Medium (600 <= w < 840, h >= 480) -> Medium / Desktop.
    auto const mediumWin = makeMetrics(760.0f, 560.0f);
    CHECK(mediumWin.resolveLayoutClass() == LayoutClass::Medium);
    CHECK(mediumWin.resolveProfile() == LayoutProfile::Desktop);
    CHECK(mediumWin.widthSizeClass() == WidthSizeClass::Medium);
    CHECK(mediumWin.heightSizeClass() == HeightSizeClass::Medium);
    CHECK(makeMetrics(600.0f, 600.0f).resolveLayoutClass() == LayoutClass::Medium);
    CHECK(makeMetrics(839.0f, 640.0f).resolveLayoutClass() == LayoutClass::Medium);

    // Expanded (840 <= w < 1200, h >= 480) -> Expanded / Desktop.
    CHECK(makeMetrics(840.0f, 640.0f).resolveLayoutClass() == LayoutClass::Expanded);
    CHECK(makeMetrics(960.0f, 660.0f).resolveLayoutClass() == LayoutClass::Expanded);
    CHECK(makeMetrics(1199.0f, 700.0f).resolveLayoutClass() == LayoutClass::Expanded);
    CHECK(makeMetrics(960.0f, 660.0f).widthSizeClass() == WidthSizeClass::Expanded);

    // Large (1200 <= w < 1600, h >= 480) -> Large / Desktop.
    CHECK(makeMetrics(1200.0f, 700.0f).resolveLayoutClass() == LayoutClass::Large);
    CHECK(makeMetrics(1920.0f, 1080.0f, 1.5f).resolveLayoutClass() == LayoutClass::Large);
    CHECK(makeMetrics(1599.0f, 900.0f).resolveLayoutClass() == LayoutClass::Large);
    CHECK(makeMetrics(1280.0f, 800.0f).widthSizeClass() == WidthSizeClass::Large);

    // ExtraLarge (w >= 1600, h >= 480) -> ExtraLarge / Desktop.
    auto const extraLargeWin = makeMetrics(1600.0f, 900.0f);
    CHECK(extraLargeWin.resolveLayoutClass() == LayoutClass::ExtraLarge);
    CHECK(extraLargeWin.resolveProfile() == LayoutProfile::Desktop);
    CHECK(extraLargeWin.widthSizeClass() == WidthSizeClass::ExtraLarge);
    CHECK(extraLargeWin.heightSizeClass() == HeightSizeClass::Expanded);
    CHECK(makeMetrics(2560.0f, 1440.0f).resolveLayoutClass() == LayoutClass::ExtraLarge);

    // effectiveFontScale clamped to [0.85f, 1.5f].
    DisplayMetrics fontDm = makeMetrics(1600.0f, 900.0f);
    fontDm.fontScale      = 0.5f;
    CHECK(near(fontDm.effectiveFontScale(), 0.85f));
    fontDm.fontScale = 1.2f;
    CHECK(near(fontDm.effectiveFontScale(), 1.2f));
    fontDm.fontScale = 2.5f;
    CHECK(near(fontDm.effectiveFontScale(), 1.5f));

    // Explicit LayoutPreference overrides.
    auto const forcedCompact = makeMetrics(
        1920.0f,
        1080.0f,
        1.0f,
        playback::ports::InputMode::MouseKeyboard,
        LayoutPreference::ForceCompactTouch
    );
    CHECK(forcedCompact.resolveLayoutClass() == LayoutClass::Compact);
    CHECK(forcedCompact.resolveProfile() == LayoutProfile::CompactTouch);

    auto const forcedDesktopSmall =
        makeMetrics(600.0f, 400.0f, 1.0f, playback::ports::InputMode::Touch, LayoutPreference::ForceDesktop);
    CHECK(forcedDesktopSmall.resolveLayoutClass() == LayoutClass::Expanded);
    CHECK(forcedDesktopSmall.resolveProfile() == LayoutProfile::Desktop);

    auto const forcedDesktopMed =
        makeMetrics(1280.0f, 720.0f, 1.0f, playback::ports::InputMode::Touch, LayoutPreference::ForceDesktop);
    CHECK(forcedDesktopMed.resolveLayoutClass() == LayoutClass::Large);
    CHECK(forcedDesktopMed.resolveProfile() == LayoutProfile::Desktop);

    auto const forcedDesktopLarge =
        makeMetrics(1600.0f, 900.0f, 1.0f, playback::ports::InputMode::Touch, LayoutPreference::ForceDesktop);
    CHECK(forcedDesktopLarge.resolveLayoutClass() == LayoutClass::ExtraLarge);
    CHECK(forcedDesktopLarge.resolveProfile() == LayoutProfile::Desktop);
}

void testAdaptiveUiMetrics() {
    using playback::ports::InputCapabilities;
    using playback::ports::InputMode;
    using playback::ports::PrimaryPointer;

    // Compact touch phone (48dp touch baseline + 56dp icon rail).
    {
        auto dm            = makeMetrics(2780.0f, 1264.0f, 3.5f, InputMode::Touch);
        dm.fontScale       = 1.25f;
        auto const metrics = buildUiMetrics(dm, 1.0f);
        CHECK(metrics.density == Density::Touch);
        CHECK(metrics.layoutClass == LayoutClass::Compact);
        CHECK(metrics.layoutProfile == LayoutProfile::CompactTouch);
        CHECK(metrics.showVirtualJoystick);
        CHECK(metrics.enableAntiDriftNumeric);
        CHECK(near(metrics.minHitSizePx, 48.0f * 3.5f));
        CHECK(near(metrics.rowHeightPx, 48.0f * 3.5f));
        CHECK(near(metrics.controlHeightPx, 44.0f * 3.5f));
        CHECK(near(metrics.touchExtraPaddingPx, 6.0f * 3.5f));
        CHECK(near(metrics.iconRailWidthPx, 56.0f * 3.5f));
        CHECK(near(metrics.sp(14.0f), 14.0f * metrics.scale * dm.effectiveFontScale()));
        CHECK(near(metrics.drawerWidthRatio, 0.38f));
        CHECK(near(metrics.detailRailRatio, 0.30f));
        CHECK(near(metrics.detailDrawerRatio, 0.46f));
        CHECK(near(metrics.sideSheetRatio, 0.38f));
        CHECK(near(metrics.multiTrackSheetRatio, 0.52f));
    }

    // Medium desktop window.
    {
        auto const dm      = makeMetrics(760.0f, 640.0f, 1.0f, InputMode::MouseKeyboard);
        auto const metrics = buildUiMetrics(dm, 1.25f);
        CHECK(metrics.density != Density::Touch);
        CHECK(metrics.layoutClass == LayoutClass::Medium);
        CHECK(metrics.layoutProfile == LayoutProfile::Desktop);
        CHECK(!metrics.showVirtualJoystick);
        CHECK(!metrics.enableAntiDriftNumeric);
        CHECK(near(metrics.minHitSizePx, 26.0f * 1.25f));
        CHECK(near(metrics.rowHeightPx, 24.0f * 1.25f));
        CHECK(near(metrics.controlHeightPx, 28.0f * 1.25f));
        CHECK(near(metrics.touchExtraPaddingPx, 0.0f));
        CHECK(near(metrics.iconRailWidthPx, 44.0f * 1.25f));
        CHECK(near(metrics.drawerWidthRatio, 0.34f));
    }

    // ExtraLarge desktop window.
    {
        auto const dm      = makeMetrics(1600.0f, 900.0f, 1.0f, InputMode::MouseKeyboard);
        auto const metrics = buildUiMetrics(dm, 1.0f);
        CHECK(metrics.layoutClass == LayoutClass::ExtraLarge);
        CHECK(near(metrics.drawerWidthRatio, 0.26f));
        CHECK(!metrics.showVirtualJoystick);
    }

    // Gamepad disables virtual joystick automatically.
    {
        auto const dmGamepad = makeMetrics(1280.0f, 720.0f, 2.0f, InputMode::Gamepad);
        CHECK(!buildUiMetrics(dmGamepad).showVirtualJoystick);

        DisplayMetrics dmCaps = makeMetrics(1280.0f, 720.0f, 2.0f, InputMode::Touch);
        dmCaps.setInputCapabilities(InputCapabilities{PrimaryPointer::Touch, false, true});
        CHECK(!buildUiMetrics(dmCaps).showVirtualJoystick);
    }
}

void testHysteresisDeadband() {
    // No previous class falls back to stateless resolution.
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(960.0f, 660.0f), std::nullopt) == LayoutClass::Expanded);

    // Compact <-> Medium around h=480dp and w=600dp.
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(800.0f, 495.0f), LayoutClass::Compact) == LayoutClass::Compact);
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(800.0f, 505.0f), LayoutClass::Compact) == LayoutClass::Medium);
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(615.0f, 600.0f), LayoutClass::Compact) == LayoutClass::Compact);
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(625.0f, 600.0f), LayoutClass::Compact) == LayoutClass::Medium);

    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(800.0f, 465.0f), LayoutClass::Medium) == LayoutClass::Medium);
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(800.0f, 455.0f), LayoutClass::Medium) == LayoutClass::Compact);
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(585.0f, 600.0f), LayoutClass::Medium) == LayoutClass::Medium);
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(575.0f, 600.0f), LayoutClass::Medium) == LayoutClass::Compact);

    // Medium <-> Expanded around w=840dp.
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(855.0f, 660.0f), LayoutClass::Medium) == LayoutClass::Medium);
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(865.0f, 660.0f), LayoutClass::Medium) == LayoutClass::Expanded);
    CHECK(
        resolveLayoutClassWithHysteresis(makeMetrics(825.0f, 660.0f), LayoutClass::Expanded) == LayoutClass::Expanded
    );
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(815.0f, 660.0f), LayoutClass::Expanded) == LayoutClass::Medium);

    // Expanded <-> Large around w=1200dp.
    CHECK(
        resolveLayoutClassWithHysteresis(makeMetrics(1215.0f, 740.0f), LayoutClass::Expanded) == LayoutClass::Expanded
    );
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(1225.0f, 740.0f), LayoutClass::Expanded) == LayoutClass::Large);
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(1185.0f, 780.0f), LayoutClass::Large) == LayoutClass::Large);
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(1175.0f, 780.0f), LayoutClass::Large) == LayoutClass::Expanded);

    // Large <-> ExtraLarge around w=1600dp.
    CHECK(resolveLayoutClassWithHysteresis(makeMetrics(1615.0f, 900.0f), LayoutClass::Large) == LayoutClass::Large);
    CHECK(
        resolveLayoutClassWithHysteresis(makeMetrics(1625.0f, 900.0f), LayoutClass::Large) == LayoutClass::ExtraLarge
    );
    CHECK(
        resolveLayoutClassWithHysteresis(makeMetrics(1585.0f, 900.0f), LayoutClass::ExtraLarge)
        == LayoutClass::ExtraLarge
    );
    CHECK(
        resolveLayoutClassWithHysteresis(makeMetrics(1575.0f, 900.0f), LayoutClass::ExtraLarge) == LayoutClass::Large
    );

    // Explicit preference bypasses hysteresis.
    auto const forced = makeMetrics(
        970.0f,
        660.0f,
        1.0f,
        playback::ports::InputMode::MouseKeyboard,
        LayoutPreference::ForceCompactTouch
    );
    CHECK(resolveLayoutClassWithHysteresis(forced, LayoutClass::Expanded) == LayoutClass::Compact);
}

void testSafeRectAndAspectFraming() {
    auto const normal = computeSafeRect(makeMetrics(
        1920.0f,
        1080.0f,
        1.0f,
        playback::ports::InputMode::MouseKeyboard,
        LayoutPreference::Auto,
        {48.0f, 24.0f, 32.0f, 16.0f}
    ));
    CHECK(near(normal.x, 48.0f));
    CHECK(near(normal.y, 24.0f));
    CHECK(near(normal.w, 1840.0f));
    CHECK(near(normal.h, 1040.0f));

    auto const overlap = computeSafeRect(makeMetrics(
        800.0f,
        600.0f,
        1.0f,
        playback::ports::InputMode::MouseKeyboard,
        LayoutPreference::Auto,
        {500.0f, 400.0f, 500.0f, 400.0f}
    ));
    CHECK(overlap.x >= 0.0f && overlap.y >= 0.0f);
    CHECK(overlap.right() <= 800.0f && overlap.bottom() <= 600.0f);
    CHECK(overlap.empty());

    auto const invalid = computeSafeRect(makeMetrics(-100.0f, 0.0f));
    CHECK(invalid.empty());

    // Ultrawide phone 2780x1264 -> centered 16:9 pillarboxed guide.
    RectF const phoneBounds{0.0f, 0.0f, 2780.0f, 1264.0f};
    RectF const frame16x9 = computeCenteredAspectRect(phoneBounds, 16.0f / 9.0f);
    CHECK(near(frame16x9.y, 0.0f));
    CHECK(near(frame16x9.h, 1264.0f));
    CHECK(near(frame16x9.w / frame16x9.h, 16.0f / 9.0f, 1e-3f));
    CHECK(near(frame16x9.x, (2780.0f - frame16x9.w) * 0.5f));

    // Taller 4:3 bounds -> centered 16:9 letterboxed guide.
    RectF const tallBounds{10.0f, 20.0f, 800.0f, 600.0f};
    RectF const letterboxed = computeCenteredAspectRect(tallBounds, 16.0f / 9.0f);
    CHECK(near(letterboxed.x, 10.0f));
    CHECK(near(letterboxed.w, 800.0f));
    CHECK(near(letterboxed.h, 450.0f));
    CHECK(near(letterboxed.y, 20.0f + (600.0f - 450.0f) * 0.5f));

    CHECK(computeCenteredAspectRect(RectF{}, 16.0f / 9.0f).empty());
    CHECK(computeCenteredAspectRect(phoneBounds, 0.0f).empty());
    CHECK(computeCenteredAspectRect(phoneBounds, std::numeric_limits<float>::quiet_NaN()).empty());
}

void testListLayoutSolver() {
    auto const checkModalCenteredInSafeRect = [](RectF const& modal, RectF const& safe) {
        CHECK(!modal.empty());
        CHECK(modal.x >= safe.x);
        CHECK(modal.y >= safe.y);
        CHECK(modal.right() <= safe.right());
        CHECK(modal.bottom() <= safe.bottom());
        float const modalCenterX = modal.x + modal.w * 0.5f;
        float const modalCenterY = modal.y + modal.h * 0.5f;
        float const safeCenterX  = safe.x + safe.w * 0.5f;
        float const safeCenterY  = safe.y + safe.h * 0.5f;
        CHECK(near(modalCenterX, safeCenterX, 1.5f));
        CHECK(near(modalCenterY, safeCenterY, 1.5f));
    };

    // ExtraLarge 1920x1080 -> 4 columns capped to 1440dp centered inside safeRect, centered ModalDialog when open.
    {
        auto const      dm = makeMetrics(1920.0f, 1080.0f);
        ListLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.detailOpen     = false;

        auto const closed = solveListLayout(in);
        CHECK(closed.layoutClass == LayoutClass::ExtraLarge);
        CHECK(!closed.fullBleed);
        CHECK(!closed.compactTopBar);
        CHECK(!closed.showExplicitCardOverflow);
        CHECK(near(closed.topBarRect.h, 48.0f));
        CHECK(closed.gridRect.w <= 1440.0f + 0.1f);
        CHECK(near(closed.gridRect.x + closed.gridRect.w * 0.5f, closed.safeRect.x + closed.safeRect.w * 0.5f, 1.5f));
        CHECK(closed.gridColumns == 4);
        CHECK(closed.detailPresentation == SurfacePresentation::Hidden);
        CHECK(closed.detailRect.empty());

        in.detailOpen   = true;
        auto const open = solveListLayout(in);
        CHECK(open.detailPresentation == SurfacePresentation::ModalDialog);
        CHECK(open.gridRect.w <= 1440.0f + 0.1f);
        checkModalCenteredInSafeRect(open.detailRect, open.safeRect);
    }

    // Large 1280x700 -> 4 columns at 1x scale full safe width, centered ModalDialog when open.
    {
        auto const      dm = makeMetrics(1280.0f, 700.0f);
        ListLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.detailOpen     = false;

        auto const closed = solveListLayout(in);
        CHECK(closed.layoutClass == LayoutClass::Large);
        CHECK(near(closed.gridRect.w, closed.safeRect.w));
        CHECK(near(closed.horizontalMarginPx, 24.0f));
        CHECK(closed.gridColumns == 4);
        CHECK(closed.detailPresentation == SurfacePresentation::Hidden);
        CHECK(closed.detailRect.empty());

        in.detailOpen   = true;
        auto const open = solveListLayout(in);
        CHECK(open.detailPresentation == SurfacePresentation::ModalDialog);
        CHECK(near(open.gridRect.w, open.safeRect.w));
        checkModalCenteredInSafeRect(open.detailRect, open.safeRect);
    }

    // Medium 760x640 -> 2 columns full safe width, centered ModalDialog when open.
    {
        auto const      dm = makeMetrics(760.0f, 640.0f);
        ListLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.detailOpen     = false;

        auto const closed = solveListLayout(in);
        CHECK(closed.layoutClass == LayoutClass::Medium);
        CHECK(closed.compactTopBar);
        CHECK(!closed.fullBleed);
        CHECK(closed.gridColumns == 2);
        CHECK(near(closed.gridRect.w, closed.safeRect.w));
        CHECK(near(closed.horizontalMarginPx, 24.0f));
        CHECK(closed.detailPresentation == SurfacePresentation::Hidden);
        CHECK(closed.detailRect.empty());

        in.detailOpen   = true;
        auto const open = solveListLayout(in);
        CHECK(open.detailPresentation == SurfacePresentation::ModalDialog);
        CHECK(near(open.gridRect.w, open.safeRect.w));
        checkModalCenteredInSafeRect(open.detailRect, open.safeRect);
    }

    // Compact landscape phone 2780x1264@3.5 -> full-bleed, 3 cols, explicit overflow, centered ModalDialog.
    {
        auto const dm = makeMetrics(
            2780.0f,
            1264.0f,
            3.5f,
            playback::ports::InputMode::Touch,
            LayoutPreference::Auto,
            {48.0f, 0.0f, 48.0f, 0.0f}
        );
        ListLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.detailOpen     = false;

        auto const closed = solveListLayout(in);
        CHECK(closed.layoutClass == LayoutClass::Compact);
        CHECK(closed.fullBleed);
        CHECK(closed.compactTopBar);
        CHECK(closed.showExplicitCardOverflow);
        CHECK(closed.gridColumns == 3);
        CHECK(closed.topBarRect.h >= 44.0f * 3.5f - 0.1f);
        CHECK(near(closed.gridRect.w, closed.safeRect.w));
        CHECK(near(closed.horizontalMarginPx, std::round(16.0f * 3.5f)));
        CHECK(closed.detailPresentation == SurfacePresentation::Hidden);
        CHECK(closed.detailRect.empty());

        in.detailOpen   = true;
        auto const open = solveListLayout(in);
        CHECK(open.detailPresentation == SurfacePresentation::ModalDialog);
        CHECK(near(open.gridRect.w, open.safeRect.w));
        checkModalCenteredInSafeRect(open.detailRect, open.safeRect);
    }

    // Compact portrait (safeW < safeH) -> BottomSheet detail presentation when open.
    {
        auto const      dm = makeMetrics(500.0f, 900.0f, 1.0f, playback::ports::InputMode::Touch);
        ListLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.detailOpen     = true;

        auto const open = solveListLayout(in);
        CHECK(open.layoutClass == LayoutClass::Compact);
        CHECK(open.detailPresentation == SurfacePresentation::BottomSheet);
        CHECK(!open.detailRect.empty());
        CHECK(near(open.detailRect.bottom(), open.safeRect.bottom()));
    }

    // Compact narrow landscape (< 600dp safe width) -> 2 columns, centered ModalDialog when open.
    {
        auto const      dm = makeMetrics(580.0f, 400.0f, 1.0f, playback::ports::InputMode::Touch);
        ListLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.detailOpen     = false;

        auto const closed = solveListLayout(in);
        CHECK(closed.layoutClass == LayoutClass::Compact);
        CHECK(closed.gridColumns == 2);
        CHECK(near(closed.gridRect.w, closed.safeRect.w));
        CHECK(closed.detailPresentation == SurfacePresentation::Hidden);
        CHECK(closed.detailRect.empty());

        in.detailOpen   = true;
        auto const open = solveListLayout(in);
        CHECK(open.detailPresentation == SurfacePresentation::ModalDialog);
        CHECK(near(open.gridRect.w, open.safeRect.w));
        checkModalCenteredInSafeRect(open.detailRect, open.safeRect);
    }
}

void testEditorLayoutSolver() {
    // ExtraLarge 1600x900: docked inspector + 44px rail + docked timeline + menu & status bars.
    {
        auto const        dm = makeMetrics(1600.0f, 900.0f);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.inspectorOpen  = true;

        auto const sol = solveEditorLayout(in);
        CHECK(sol.layoutClass == LayoutClass::ExtraLarge);
        CHECK(sol.showMenuBar);
        CHECK(sol.showStatusBar);
        CHECK(sol.showInspectorRail);
        CHECK(!sol.showOverviewMinimap);
        CHECK(!sol.useFixedCenterPlayhead);
        CHECK(!sol.showVirtualCameraRig);
        CHECK(sol.timelineTrackLimit == 0);
        CHECK(sol.inspectorPresentation == SurfacePresentation::DockedPane);
        CHECK(sol.timelinePresentation == SurfacePresentation::DockedPane);
        CHECK(near(sol.viewportRect.w + sol.inspectorRect.w + sol.inspectorRailRect.w, sol.safeRect.w));
        CHECK(
            near(sol.topChromeRect.h + sol.viewportRect.h + sol.timelineRect.h + sol.statusBarRect.h, sol.safeRect.h)
        );

        in.inspectorOpen  = false;
        auto const noInsp = solveEditorLayout(in);
        CHECK(noInsp.inspectorPresentation == SurfacePresentation::Hidden);
        CHECK(noInsp.inspectorRect.empty());
        CHECK(near(noInsp.viewportRect.w + noInsp.inspectorRailRect.w, noInsp.safeRect.w));
    }

    // Large 1280x800: docked inspector + 44px rail + docked timeline.
    {
        auto const        dm = makeMetrics(1280.0f, 800.0f);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.inspectorOpen  = true;

        auto const sol = solveEditorLayout(in);
        CHECK(sol.layoutClass == LayoutClass::Large);
        CHECK(sol.inspectorPresentation == SurfacePresentation::DockedPane);
        CHECK(sol.timelinePresentation == SurfacePresentation::DockedPane);
        CHECK(near(sol.viewportRect.w + sol.inspectorRect.w + sol.inspectorRailRect.w, sol.safeRect.w));
    }

    // Medium 760x640 (pointer): 44dp rail on far right, overlay inspector drawer, compact 2-track timeline.
    {
        auto const        dm = makeMetrics(760.0f, 640.0f);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.inspectorOpen  = true;

        auto const open = solveEditorLayout(in);
        CHECK(open.layoutClass == LayoutClass::Medium);
        CHECK(open.showMenuBar);
        CHECK(open.showStatusBar);
        CHECK(open.showInspectorRail);
        CHECK(!open.showOverviewMinimap);
        CHECK(!open.useFixedCenterPlayhead);
        CHECK(!open.showVirtualCameraRig);
        CHECK(open.timelineTrackLimit == 2);
        CHECK(open.timelinePresentation == SurfacePresentation::DockedPane);
        CHECK(open.timelineRect.h >= 149.9f && open.timelineRect.h <= 192.1f);
        CHECK(near(open.inspectorRailRect.w, 44.0f));
        CHECK(near(open.inspectorRailRect.right(), open.safeRect.right()));
        CHECK(open.inspectorPresentation == SurfacePresentation::OverlayDrawer);
        CHECK(near(open.inspectorRect.w, 310.0f));
        CHECK(near(open.inspectorRect.right(), open.inspectorRailRect.x));
        // Overlay drawer must not shrink the underlying viewport width.
        CHECK(near(open.viewportRect.w, open.safeRect.w - open.inspectorRailRect.w));

        in.inspectorOpen  = false;
        auto const closed = solveEditorLayout(in);
        CHECK(closed.inspectorPresentation == SurfacePresentation::Hidden);
        CHECK(closed.inspectorRect.empty());
        CHECK(near(closed.viewportRect.w, open.viewportRect.w));
    }

    // Medium 760x640 (touch): rail width follows uiMetrics.iconRailWidthPx (56dp).
    {
        auto const        dm = makeMetrics(760.0f, 640.0f, 1.0f, playback::ports::InputMode::Touch);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.inspectorOpen  = false;

        auto const sol = solveEditorLayout(in);
        CHECK(sol.layoutClass == LayoutClass::Medium);
        CHECK(near(sol.inspectorRailRect.w, 56.0f));
        CHECK(sol.showVirtualCameraRig);
    }

    // Compact 2780x1264@3.5: full-bleed viewport, 16:9 guide, FloatingPill / BottomSheet / SideSheet / FocusClean /
    // JogWheel.
    {
        auto const dm = makeMetrics(
            2780.0f,
            1264.0f,
            3.5f,
            playback::ports::InputMode::Touch,
            LayoutPreference::Auto,
            {48.0f, 0.0f, 48.0f, 0.0f}
        );
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.inspectorOpen  = false;
        in.multiTrackOpen = false;
        in.jogWheelOpen   = false;
        in.focusCleanMode = false;

        auto const pill = solveEditorLayout(in);
        CHECK(pill.layoutClass == LayoutClass::Compact);
        CHECK(!pill.showMenuBar);
        CHECK(!pill.showStatusBar);
        CHECK(!pill.showInspectorRail);
        CHECK(pill.useFixedCenterPlayhead);
        CHECK(pill.showVirtualCameraRig);
        CHECK(near(pill.viewportRect.x, 0.0f) && near(pill.viewportRect.y, 0.0f));
        CHECK(near(pill.viewportRect.w, 2780.0f) && near(pill.viewportRect.h, 1264.0f));
        CHECK(near(pill.framing16x9Rect.w / pill.framing16x9Rect.h, 16.0f / 9.0f, 1e-3f));
        CHECK(near(pill.topChromeRect.y, pill.safeRect.y));
        CHECK(near(pill.topChromeRect.h, 44.0f * 3.5f));
        CHECK(pill.inspectorPresentation == SurfacePresentation::Hidden);
        CHECK(pill.timelinePresentation == SurfacePresentation::FloatingPill);
        CHECK(near(pill.timelineRect.h, 64.0f * 3.5f));
        CHECK(near(pill.contextStripRect.h, 36.0f * 3.5f));
        CHECK(near(pill.contextStripRect.bottom(), pill.timelineRect.y));
        CHECK(pill.jogWheelRect.empty());

        // Inspector SideSheet (38% safeW) suppresses virtual camera rig.
        EditorLayoutInput withInsp = in;
        withInsp.inspectorOpen     = true;
        auto const inspSol         = solveEditorLayout(withInsp);
        CHECK(inspSol.inspectorPresentation == SurfacePresentation::SideSheet);
        CHECK(near(inspSol.inspectorRect.w, inspSol.safeRect.w * 0.38f));
        CHECK(near(inspSol.inspectorRect.right(), inspSol.safeRect.right()));
        CHECK(!inspSol.showVirtualCameraRig);

        // Multi-track BottomSheet (52% safeH, 3-track limit) suppresses virtual camera rig.
        EditorLayoutInput withSheet = in;
        withSheet.multiTrackOpen    = true;
        auto const sheetSol         = solveEditorLayout(withSheet);
        CHECK(sheetSol.timelinePresentation == SurfacePresentation::BottomSheet);
        CHECK(sheetSol.timelineTrackLimit == 3);
        CHECK(near(sheetSol.timelineRect.h, sheetSol.safeRect.h * 0.52f));
        CHECK(!sheetSol.showVirtualCameraRig);

        // Focus-clean mode hides timeline & virtual camera rig.
        EditorLayoutInput cleanIn = in;
        cleanIn.focusCleanMode    = true;
        auto const cleanSol       = solveEditorLayout(cleanIn);
        CHECK(cleanSol.timelinePresentation == SurfacePresentation::Hidden);
        CHECK(cleanSol.timelineRect.empty());
        CHECK(!cleanSol.showVirtualCameraRig);

        // Jog wheel rect appears in bottom-right of safeRect when enabled.
        EditorLayoutInput jogIn = in;
        jogIn.jogWheelOpen      = true;
        auto const jogSol       = solveEditorLayout(jogIn);
        CHECK(!jogSol.jogWheelRect.empty());
        CHECK(jogSol.jogWheelRect.right() <= jogSol.safeRect.right());
        CHECK(jogSol.jogWheelRect.bottom() <= jogSol.safeRect.bottom());
        CHECK(jogSol.jogWheelRect.x > jogSol.safeRect.x + jogSol.safeRect.w * 0.5f);
    }
}

void testTouchDisambiguator() {
    TouchDisambiguator td;
    CHECK(td.state() == TouchDisambiguationState::Idle);

    // Quick tap (< 8dp, up at 60ms).
    CHECK(td.onDown(100.0f, 100.0f, 1000, true) == TouchDisambiguationEvent::None);
    CHECK(td.state() == TouchDisambiguationState::Pending);
    CHECK(td.onMove(104.0f, 103.0f, 1040, 1.0f) == TouchDisambiguationEvent::None);
    CHECK(td.onUp(1060) == TouchDisambiguationEvent::Tap);
    CHECK(td.state() == TouchDisambiguationState::Idle);

    // Tap held past kHoldDragMs (140ms) but lifted before kLongPressMs (400ms) without exceeding slop -> still Tap.
    CHECK(td.onDown(50.0f, 50.0f, 2000, true) == TouchDisambiguationEvent::None);
    CHECK(td.update(2200) == TouchDisambiguationEvent::None);
    CHECK(td.state() == TouchDisambiguationState::Pending);
    CHECK(td.onUp(2250) == TouchDisambiguationEvent::Tap);
    CHECK(td.state() == TouchDisambiguationState::Idle);

    // Quick swipe in scrollable region (< 140ms, > 8dp) -> ScrollBegin / ScrollMove / Ended.
    CHECK(td.onDown(100.0f, 100.0f, 3000, true) == TouchDisambiguationEvent::None);
    CHECK(td.onMove(112.0f, 100.0f, 3050, 1.0f) == TouchDisambiguationEvent::ScrollBegin);
    CHECK(td.state() == TouchDisambiguationState::Scrolling);
    CHECK(td.onMove(130.0f, 102.0f, 3080, 1.0f) == TouchDisambiguationEvent::ScrollMove);
    CHECK(near(td.deltaX(), 18.0f));
    CHECK(near(td.totalDeltaX(), 30.0f));
    CHECK(td.onUp(3100) == TouchDisambiguationEvent::Ended);
    CHECK(td.state() == TouchDisambiguationState::Idle);

    // Quick drag outside scrollable region -> HoldDragBegin immediately after slop.
    CHECK(td.onDown(100.0f, 100.0f, 4000, false) == TouchDisambiguationEvent::None);
    CHECK(td.onMove(115.0f, 100.0f, 4040, 1.0f) == TouchDisambiguationEvent::HoldDragBegin);
    CHECK(td.state() == TouchDisambiguationState::HoldDragging);
    CHECK(td.onMove(125.0f, 105.0f, 4070, 1.0f) == TouchDisambiguationEvent::HoldDragMove);
    CHECK(td.onUp(4100) == TouchDisambiguationEvent::Ended);
    CHECK(td.state() == TouchDisambiguationState::Idle);

    // Hold >= 140ms in scrollable region, then move > 8dp -> HoldDragBegin instead of ScrollBegin.
    CHECK(td.onDown(200.0f, 200.0f, 5000, true) == TouchDisambiguationEvent::None);
    CHECK(td.update(5140) == TouchDisambiguationEvent::None);
    CHECK(td.onMove(215.0f, 200.0f, 5180, 1.0f) == TouchDisambiguationEvent::HoldDragBegin);
    CHECK(td.state() == TouchDisambiguationState::HoldDragging);
    CHECK(td.onMove(230.0f, 200.0f, 5210, 1.0f) == TouchDisambiguationEvent::HoldDragMove);
    CHECK(td.onUp(5250) == TouchDisambiguationEvent::Ended);

    // Long press at 400ms within slop (high DPI = 3.0 -> 24px slop).
    CHECK(td.onDown(300.0f, 300.0f, 6000, true) == TouchDisambiguationEvent::None);
    CHECK(td.onMove(320.0f, 300.0f, 6100, 3.0f) == TouchDisambiguationEvent::None);
    CHECK(td.update(6399) == TouchDisambiguationEvent::None);
    CHECK(td.update(6400) == TouchDisambiguationEvent::LongPress);
    CHECK(td.state() == TouchDisambiguationState::LongPressed);
    CHECK(td.update(6500) == TouchDisambiguationEvent::None);
    CHECK(td.onMove(360.0f, 300.0f, 6520, 3.0f) == TouchDisambiguationEvent::None);
    CHECK(td.onUp(6600) == TouchDisambiguationEvent::Ended);
    CHECK(td.state() == TouchDisambiguationState::Idle);

    // Reset clears active state safely.
    (void)td.onDown(10.0f, 10.0f, 7000, true);
    td.reset();
    CHECK(td.state() == TouchDisambiguationState::Idle);
    CHECK(td.onUp(7050) == TouchDisambiguationEvent::None);
}

void testEditorCommandSpec() {
    auto const globalCmds = contextStripCommands(ContextStripMode::Global);
    CHECK(globalCmds.size() == 5);
    CHECK(globalCmds[0] == EditorCommandId::AddKeyframe);
    CHECK(globalCmds[1] == EditorCommandId::SplitClip);
    CHECK(globalCmds[2] == EditorCommandId::AddMarker);
    CHECK(globalCmds[3] == EditorCommandId::SpeedTool);
    CHECK(globalCmds[4] == EditorCommandId::MoreMenu);

    auto const kfCmds = contextStripCommands(ContextStripMode::KeyframeSelected);
    CHECK(kfCmds.size() == 5);
    CHECK(kfCmds[0] == EditorCommandId::UpdatePose);
    CHECK(kfCmds[1] == EditorCommandId::CycleEasing);
    CHECK(kfCmds[2] == EditorCommandId::LookAtTarget);
    CHECK(kfCmds[3] == EditorCommandId::Duplicate);
    CHECK(kfCmds[4] == EditorCommandId::Delete);

    auto const clipCmds = contextStripCommands(ContextStripMode::ClipSelected);
    CHECK(clipCmds.size() == 5);
    CHECK(clipCmds[0] == EditorCommandId::SplitClip);
    CHECK(clipCmds[1] == EditorCommandId::TrimIn);
    CHECK(clipCmds[2] == EditorCommandId::TrimOut);
    CHECK(clipCmds[3] == EditorCommandId::ToggleExport);
    CHECK(clipCmds[4] == EditorCommandId::Delete);

    CHECK(!contextStripModeName(ContextStripMode::Global).empty());
    CHECK(!contextStripModeName(ContextStripMode::KeyframeSelected).empty());
    CHECK(!contextStripModeName(ContextStripMode::ClipSelected).empty());
    for (auto cmd : globalCmds) {
        CHECK(!editorCommandName(cmd).empty());
    }
    for (auto cmd : kfCmds) {
        CHECK(!editorCommandName(cmd).empty());
    }
    for (auto cmd : clipCmds) {
        CHECK(!editorCommandName(cmd).empty());
    }
}

void testSafeAreaBoundsAcrossAllTiers() {
    auto const rectInsideSafe = [](RectF const& inner, RectF const& safe) {
        return inner.x >= safe.x - 0.1f && inner.y >= safe.y - 0.1f && inner.right() <= safe.right() + 0.1f
            && inner.bottom() <= safe.bottom() + 0.1f;
    };

    SafeAreaInsets const insets{44.0f, 28.0f, 16.0f, 24.0f};

    // 1. Compact landscape (1280x720, touch, dp=2.0f): full-bleed 3D viewport, interactive chrome stays inside
    // safeRect.
    {
        auto const dm =
            makeMetrics(1280.0f, 720.0f, 2.0f, playback::ports::InputMode::Touch, LayoutPreference::Auto, insets);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.inspectorOpen  = true;
        in.jogWheelOpen   = true;

        auto const sol = solveEditorLayout(in);
        CHECK(sol.layoutClass == LayoutClass::Compact);
        CHECK(near(sol.safeRect.x, insets.left));
        CHECK(near(sol.safeRect.y, insets.top));
        CHECK(near(sol.safeRect.w, 1280.0f - insets.left - insets.right));
        CHECK(near(sol.safeRect.h, 720.0f - insets.top - insets.bottom));
        CHECK(near(sol.viewportRect.x, 0.0f));
        CHECK(near(sol.viewportRect.y, 0.0f));
        CHECK(near(sol.viewportRect.w, 1280.0f));
        CHECK(near(sol.viewportRect.h, 720.0f));
        CHECK(sol.inspectorPresentation == SurfacePresentation::SideSheet);
        CHECK(rectInsideSafe(sol.topChromeRect, sol.safeRect));
        CHECK(rectInsideSafe(sol.inspectorRect, sol.safeRect));
        CHECK(rectInsideSafe(sol.timelineRect, sol.safeRect));
        CHECK(rectInsideSafe(sol.contextStripRect, sol.safeRect));
        CHECK(rectInsideSafe(sol.jogWheelRect, sol.safeRect));

        in.multiTrackOpen   = true;
        auto const solMulti = solveEditorLayout(in);
        CHECK(solMulti.timelinePresentation == SurfacePresentation::BottomSheet);
        CHECK(rectInsideSafe(solMulti.timelineRect, solMulti.safeRect));
        CHECK(rectInsideSafe(solMulti.contextStripRect, solMulti.safeRect));
    }

    // 2. Compact portrait (720x1280, touch, dp=2.0f): list BottomSheet stays inside safeRect.
    {
        auto const dm =
            makeMetrics(720.0f, 1280.0f, 2.0f, playback::ports::InputMode::Touch, LayoutPreference::Auto, insets);
        ListLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.detailOpen     = true;

        auto const sol = solveListLayout(in);
        CHECK(sol.layoutClass == LayoutClass::Compact);
        CHECK(sol.detailPresentation == SurfacePresentation::BottomSheet);
        CHECK(sol.detailRect.x >= sol.safeRect.x - 0.1f);
        CHECK(sol.detailRect.right() <= sol.safeRect.right() + 0.1f);
        CHECK(sol.detailRect.bottom() <= sol.safeRect.bottom() + 0.1f);
    }

    // 3. Medium touch tablet (1600x1200, dp=2.0f -> 800x600dp): rail, inspector, viewport, timeline inside safeRect.
    {
        auto const dm =
            makeMetrics(1600.0f, 1200.0f, 2.0f, playback::ports::InputMode::Touch, LayoutPreference::Auto, insets);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.inspectorOpen  = true;

        auto const sol = solveEditorLayout(in);
        CHECK(sol.layoutClass == LayoutClass::Medium);
        CHECK(near(sol.inspectorRailRect.w, 56.0f * 2.0f));
        CHECK(rectInsideSafe(sol.inspectorRailRect, sol.safeRect));
        CHECK(rectInsideSafe(sol.inspectorRect, sol.safeRect));
        CHECK(rectInsideSafe(sol.viewportRect, sol.safeRect));
        CHECK(rectInsideSafe(sol.timelineRect, sol.safeRect));
    }

    // 4. ExtraLarge desktop (2560x1440, dp=1.0f): gridRect centered inside safeRect with w == 1440.
    {
        auto const dm = makeMetrics(
            2560.0f,
            1440.0f,
            1.0f,
            playback::ports::InputMode::MouseKeyboard,
            LayoutPreference::Auto,
            insets
        );
        ListLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        in.detailOpen     = false;

        auto const sol = solveListLayout(in);
        CHECK(sol.layoutClass == LayoutClass::ExtraLarge);
        CHECK(near(sol.gridRect.w, 1440.0f));
        CHECK(near(sol.gridRect.x + sol.gridRect.w * 0.5f, sol.safeRect.x + sol.safeRect.w * 0.5f, 1.5f));
        CHECK(rectInsideSafe(sol.gridRect, sol.safeRect));
    }
}

void testVirtualCameraRigAndDefaults() {
    // Medium & Expanded touch devices show the virtual camera rig when joystick is enabled and not in focus-clean mode.
    for (auto const& [w, h, expectedClass] : {
             std::tuple<float, float, LayoutClass>{760.0f,  640.0f, LayoutClass::Medium  },
             std::tuple<float, float, LayoutClass>{1024.0f, 768.0f, LayoutClass::Expanded},
    }) {
        auto const        dm = makeMetrics(w, h, 1.0f, playback::ports::InputMode::Touch);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        CHECK(in.uiMetrics.isTouch());
        CHECK(in.uiMetrics.showVirtualJoystick);

        auto const sol = solveEditorLayout(in);
        CHECK(sol.layoutClass == expectedClass);
        CHECK(sol.showVirtualCameraRig);

        EditorLayoutInput cleanIn = in;
        cleanIn.focusCleanMode    = true;
        CHECK(!solveEditorLayout(cleanIn).showVirtualCameraRig);

        EditorLayoutInput hiddenRigIn             = in;
        hiddenRigIn.uiMetrics.showVirtualJoystick = false;
        CHECK(!solveEditorLayout(hiddenRigIn).showVirtualCameraRig);
    }

    // Desktop (MouseKeyboard) keeps virtual camera rig hidden across Medium / Expanded / Large / ExtraLarge.
    for (auto const& [w, h, expectedClass] : {
             std::tuple<float, float, LayoutClass>{760.0f,  640.0f, LayoutClass::Medium    },
             std::tuple<float, float, LayoutClass>{1024.0f, 768.0f, LayoutClass::Expanded  },
             std::tuple<float, float, LayoutClass>{1280.0f, 800.0f, LayoutClass::Large     },
             std::tuple<float, float, LayoutClass>{1600.0f, 900.0f, LayoutClass::ExtraLarge},
    }) {
        auto const        dm = makeMetrics(w, h, 1.0f, playback::ports::InputMode::MouseKeyboard);
        EditorLayoutInput in{};
        in.displayMetrics = dm;
        in.uiMetrics      = buildUiMetrics(dm);
        CHECK(!in.uiMetrics.isTouch());

        auto const sol = solveEditorLayout(in);
        CHECK(sol.layoutClass == expectedClass);
        CHECK(!sol.showVirtualCameraRig);
    }

    // EditorLayoutPreferences defaults to touch virtual joystick enabled.
    CHECK(playback::state::EditorLayoutPreferences{}.showTouchVirtualJoystick);
}

} // namespace

void runAdaptiveLayoutSolverTests() {
    gFailureCount = 0;
    testLayoutClassAndProfileResolution();
    testAdaptiveUiMetrics();
    testHysteresisDeadband();
    testSafeRectAndAspectFraming();
    testListLayoutSolver();
    testEditorLayoutSolver();
    testTouchDisambiguator();
    testEditorCommandSpec();
    testSafeAreaBoundsAcrossAllTiers();
    testVirtualCameraRigAndDefaults();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " AdaptiveLayoutSolver test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}

namespace {

struct AdaptiveLayoutSolverAutoRunner {
    AdaptiveLayoutSolverAutoRunner() { runAdaptiveLayoutSolverTests(); }
} gAdaptiveLayoutSolverAutoRunner;

} // namespace
