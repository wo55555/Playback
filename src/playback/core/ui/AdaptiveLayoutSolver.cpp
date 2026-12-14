#include "playback/core/ui/AdaptiveLayoutSolver.h"

#include <algorithm>
#include <cmath>

namespace playback::core::ui {

namespace {

[[nodiscard]] float sanitizePositive(float value, float fallback) noexcept {
    return (std::isfinite(value) && value > 0.0f) ? value : fallback;
}

[[nodiscard]] float sanitizeNonNegative(float value) noexcept {
    return (std::isfinite(value) && value > 0.0f) ? value : 0.0f;
}

[[nodiscard]] float safeClamp(float value, float lo, float hi) noexcept {
    if (hi < lo) {
        return hi;
    }
    return std::clamp(value, lo, hi);
}

[[nodiscard]] LayoutClass classifyWidthNonCompact(float w) noexcept {
    if (w < 840.0f) {
        return LayoutClass::Medium;
    }
    if (w < 1200.0f) {
        return LayoutClass::Expanded;
    }
    if (w < 1600.0f) {
        return LayoutClass::Large;
    }
    return LayoutClass::ExtraLarge;
}

[[nodiscard]] RectF
computeCenteredDetailModalRect(RectF safeRect, LayoutClass layoutClass, float dp, float scale) noexcept {
    float marginX = 0.0f;
    float marginY = 0.0f;
    float modalW  = 0.0f;
    float modalH  = 0.0f;

    if (layoutClass == LayoutClass::Compact) {
        marginX             = std::round(16.0f * dp);
        marginY             = std::round(8.0f * dp);
        float const availW  = std::max(0.0f, safeRect.w - marginX * 2.0f);
        float const usableH = std::max(0.0f, safeRect.h - marginY * 2.0f);
        modalW =
            std::round(safeClamp(safeRect.w * 0.78f, std::min(440.0f * dp, availW), std::min(580.0f * dp, availW)));
        modalH = std::round(safeClamp(safeRect.h * 0.82f, std::min(260.0f * dp, usableH), usableH));
    } else if (layoutClass == LayoutClass::Medium) {
        marginX            = std::round(24.0f * scale);
        marginY            = std::round(20.0f * scale);
        float const availW = std::max(0.0f, safeRect.w - marginX * 2.0f);
        float const availH = std::max(0.0f, safeRect.h - marginY * 2.0f);
        modalW             = std::round(
            safeClamp(safeRect.w * 0.76f, std::min(480.0f * scale, availW), std::min(680.0f * scale, availW))
        );
        modalH = std::round(
            safeClamp(safeRect.h * 0.62f, std::min(310.0f * scale, availH), std::min(385.0f * scale, availH))
        );
    } else {
        marginX            = std::round(32.0f * scale);
        marginY            = std::round(28.0f * scale);
        float const availW = std::max(0.0f, safeRect.w - marginX * 2.0f);
        float const availH = std::max(0.0f, safeRect.h - marginY * 2.0f);
        modalW             = std::round(
            safeClamp(safeRect.w * 0.54f, std::min(640.0f * scale, availW), std::min(760.0f * scale, availW))
        );
        modalH = std::round(
            safeClamp(safeRect.h * 0.46f, std::min(335.0f * scale, availH), std::min(385.0f * scale, availH))
        );
    }

    float const x = safeRect.x + std::round((safeRect.w - modalW) * 0.5f);
    float const y = safeRect.y + std::round((safeRect.h - modalH) * 0.5f);
    return RectF{x, y, modalW, modalH};
}

} // namespace

LayoutClass resolveLayoutClassWithHysteresis(
    DisplayMetrics const&      dm,
    std::optional<LayoutClass> previous,
    float                      hysteresisDp
) noexcept {
    if (dm.preference != LayoutPreference::Auto || !previous.has_value()) {
        return dm.resolveLayoutClass();
    }

    float const band = safeClamp(sanitizeNonNegative(hysteresisDp), 0.0f, 100.0f);
    float const w    = dm.logicalWidthDp();
    float const h    = dm.logicalHeightDp();

    switch (*previous) {
    case LayoutClass::Compact:
        if (h < 480.0f + band || w < 600.0f + band) {
            return LayoutClass::Compact;
        }
        return classifyWidthNonCompact(w);

    case LayoutClass::Medium:
        if (h < 480.0f - band || w < 600.0f - band) {
            return LayoutClass::Compact;
        }
        if (w >= 840.0f + band) {
            return classifyWidthNonCompact(w);
        }
        return LayoutClass::Medium;

    case LayoutClass::Expanded:
        if (h < 480.0f - band || w < 600.0f - band) {
            return LayoutClass::Compact;
        }
        if (w < 840.0f - band) {
            return LayoutClass::Medium;
        }
        if (w >= 1200.0f + band) {
            return (w >= 1600.0f + band) ? LayoutClass::ExtraLarge : LayoutClass::Large;
        }
        return LayoutClass::Expanded;

    case LayoutClass::Large:
        if (h < 480.0f - band || w < 600.0f - band) {
            return LayoutClass::Compact;
        }
        if (w < 840.0f - band) {
            return LayoutClass::Medium;
        }
        if (w < 1200.0f - band) {
            return LayoutClass::Expanded;
        }
        if (w >= 1600.0f + band) {
            return LayoutClass::ExtraLarge;
        }
        return LayoutClass::Large;

    case LayoutClass::ExtraLarge:
    default:
        if (h < 480.0f - band || w < 600.0f - band) {
            return LayoutClass::Compact;
        }
        if (w < 840.0f - band) {
            return LayoutClass::Medium;
        }
        if (w < 1200.0f - band) {
            return LayoutClass::Expanded;
        }
        if (w < 1600.0f - band) {
            return LayoutClass::Large;
        }
        return LayoutClass::ExtraLarge;
    }
}

RectF computeSafeRect(DisplayMetrics const& dm) noexcept {
    float const fbW = sanitizeNonNegative(dm.framebufferWidth);
    float const fbH = sanitizeNonNegative(dm.framebufferHeight);
    if (fbW <= 0.0f || fbH <= 0.0f) {
        return RectF{};
    }

    float const left   = sanitizeNonNegative(dm.safeArea.left);
    float const top    = sanitizeNonNegative(dm.safeArea.top);
    float const right  = sanitizeNonNegative(dm.safeArea.right);
    float const bottom = sanitizeNonNegative(dm.safeArea.bottom);

    float const x0 = std::clamp(left, 0.0f, fbW);
    float const y0 = std::clamp(top, 0.0f, fbH);
    float const x1 = std::clamp(fbW - right, x0, fbW);
    float const y1 = std::clamp(fbH - bottom, y0, fbH);

    return RectF{x0, y0, x1 - x0, y1 - y0};
}

RectF computeCenteredAspectRect(RectF bounds, float aspectRatio) noexcept {
    if (bounds.empty() || !std::isfinite(aspectRatio) || aspectRatio <= 0.0f) {
        return RectF{};
    }

    float const boundsAspect = bounds.w / bounds.h;
    if (boundsAspect > aspectRatio) {
        float const h = bounds.h;
        float const w = h * aspectRatio;
        return RectF{bounds.x + 0.5f * (bounds.w - w), bounds.y, w, h};
    }

    float const w = bounds.w;
    float const h = w / aspectRatio;
    return RectF{bounds.x, bounds.y + 0.5f * (bounds.h - h), w, h};
}

ListLayoutSolution solveListLayout(ListLayoutInput const& input) noexcept {
    ListLayoutSolution out{};
    out.layoutClass = resolveLayoutClassWithHysteresis(input.displayMetrics, input.previousClass, input.hysteresisDp);
    out.safeRect    = computeSafeRect(input.displayMetrics);

    float const dp = input.displayMetrics.effectiveDpi();
    float const scale =
        (std::isfinite(input.uiMetrics.scale) && input.uiMetrics.scale > 0.25f) ? input.uiMetrics.scale : 1.0f;
    float const unit        = input.uiMetrics.isTouch() ? dp : scale;
    float const safeW       = out.safeRect.w;
    float const safeH       = out.safeRect.h;
    float const safeWidthDp = safeW / dp;

    if (out.layoutClass == LayoutClass::Compact) {
        out.fullBleed                = true;
        out.compactTopBar            = true;
        out.showExplicitCardOverflow = true;

        out.horizontalMarginPx = std::round((safeWidthDp < 400.0f ? 12.0f : 16.0f) * dp);

        float const topBarH = std::min(std::max(44.0f * dp, 40.0f * scale), safeH);
        out.topBarRect      = RectF{out.safeRect.x, out.safeRect.y, safeW, topBarH};

        float const contentY = out.topBarRect.bottom();
        float const contentH = std::max(0.0f, out.safeRect.bottom() - contentY);
        out.cardGapPx        = std::round(std::max(10.0f * dp, 10.0f * scale));
        out.gridRect         = RectF{out.safeRect.x, contentY, safeW, contentH};
        out.gridColumns      = (safeW >= safeH) ? 3 : ((safeWidthDp < 440.0f) ? 1 : 2);

        if (input.detailOpen) {
            if (safeW < safeH) {
                out.detailPresentation = SurfacePresentation::BottomSheet;
                float const maxSheetH  = safeH * 0.82f;
                float const minSheetH  = std::min(320.0f * dp, maxSheetH);
                float const sheetH     = std::round(safeClamp(safeH * 0.68f, minSheetH, maxSheetH));
                out.detailRect         = RectF{out.safeRect.x, out.safeRect.bottom() - sheetH, safeW, sheetH};
            } else {
                out.detailPresentation = SurfacePresentation::ModalDialog;
                out.detailRect         = computeCenteredDetailModalRect(out.safeRect, out.layoutClass, dp, scale);
            }
        } else {
            out.detailPresentation = SurfacePresentation::Hidden;
            out.detailRect         = RectF{};
        }
        return out;
    }

    if (out.layoutClass == LayoutClass::Medium) {
        out.fullBleed                = false;
        out.compactTopBar            = true;
        out.showExplicitCardOverflow = input.uiMetrics.isTouch();

        out.horizontalMarginPx = std::round(24.0f * unit);

        float const topBarH = std::min(std::round(44.0f * unit), safeH);
        out.topBarRect      = RectF{out.safeRect.x, out.safeRect.y, safeW, topBarH};

        float const contentY = out.topBarRect.bottom();
        float const contentH = std::max(0.0f, out.safeRect.bottom() - contentY);
        out.cardGapPx        = std::round(12.0f * unit);
        out.gridRect         = RectF{out.safeRect.x, contentY, safeW, contentH};
        out.gridColumns      = 2;

        if (input.detailOpen) {
            out.detailPresentation = SurfacePresentation::ModalDialog;
            out.detailRect         = computeCenteredDetailModalRect(out.safeRect, out.layoutClass, dp, scale);
        } else {
            out.detailPresentation = SurfacePresentation::Hidden;
            out.detailRect         = RectF{};
        }
        return out;
    }

    // Expanded / Large / ExtraLarge
    out.fullBleed                = false;
    out.compactTopBar            = false;
    out.showExplicitCardOverflow = input.uiMetrics.isTouch();

    out.horizontalMarginPx = std::round(24.0f * unit);
    float const contentW =
        (out.layoutClass == LayoutClass::ExtraLarge && safeW > 1440.0f * unit) ? std::round(1440.0f * unit) : safeW;
    float const contentX = out.safeRect.x + std::round((safeW - contentW) * 0.5f);

    float const topBarH = std::min(std::round(48.0f * unit), safeH);
    out.topBarRect      = RectF{contentX, out.safeRect.y, contentW, topBarH};

    float const contentY = out.topBarRect.bottom();
    float const contentH = std::max(0.0f, out.safeRect.bottom() - contentY);
    out.cardGapPx        = std::round(14.0f * unit);
    out.gridRect         = RectF{contentX, contentY, contentW, contentH};

    float const minCard = 290.0f * scale;
    int const   rawCols = (minCard > 0.0f) ? static_cast<int>(std::floor(contentW / minCard)) : 2;
    if (out.layoutClass == LayoutClass::ExtraLarge) {
        out.gridColumns = 4;
    } else if (out.layoutClass == LayoutClass::Large) {
        out.gridColumns = std::clamp(rawCols, 3, 4);
    } else {
        out.gridColumns = std::clamp(rawCols, 2, 3);
    }

    if (input.detailOpen) {
        out.detailPresentation = SurfacePresentation::ModalDialog;
        out.detailRect         = computeCenteredDetailModalRect(out.safeRect, out.layoutClass, dp, scale);
    } else {
        out.detailPresentation = SurfacePresentation::Hidden;
        out.detailRect         = RectF{};
    }
    return out;
}

EditorLayoutSolution solveEditorLayout(EditorLayoutInput const& input) noexcept {
    EditorLayoutSolution out{};
    out.layoutClass = resolveLayoutClassWithHysteresis(input.displayMetrics, input.previousClass, input.hysteresisDp);
    out.safeRect    = computeSafeRect(input.displayMetrics);

    float const dp = input.displayMetrics.effectiveDpi();
    float const scale =
        (std::isfinite(input.uiMetrics.scale) && input.uiMetrics.scale > 0.25f) ? input.uiMetrics.scale : 1.0f;
    float const safeW  = out.safeRect.w;
    float const safeH  = out.safeRect.h;
    float const aspect = sanitizePositive(input.targetAspectRatio, 16.0f / 9.0f);

    if (out.layoutClass == LayoutClass::Compact) {
        float const fbW = sanitizeNonNegative(input.displayMetrics.framebufferWidth);
        float const fbH = sanitizeNonNegative(input.displayMetrics.framebufferHeight);

        out.showMenuBar            = false;
        out.showStatusBar          = false;
        out.statusBarRect          = RectF{};
        out.showInspectorRail      = false;
        out.inspectorRailRect      = RectF{};
        out.transportBarRect       = RectF{};
        out.contextStripRect       = RectF{};
        out.jogWheelRect           = RectF{};
        out.useFixedCenterPlayhead = false;
        out.hideNativeMovementControls =
            input.multiTrackOpen || input.inspectorOpen || input.modalOpen || input.tickInputOpen;
        out.showVirtualCameraRig =
            input.uiMetrics.showVirtualJoystick && !input.focusCleanMode && !out.hideNativeMovementControls;

        out.viewportRect    = RectF{0.0f, 0.0f, fbW, fbH};
        out.framing16x9Rect = computeCenteredAspectRect(out.viewportRect, aspect);

        // Centered native top three-button exclusion zone (528, 0, 224, 96 at 1280x720)
        if (fbW > 0.0f && fbH > 0.0f) {
            float const exclW          = std::round(safeClamp(fbW * (224.0f / 1280.0f), 160.0f, 320.0f));
            float const exclH          = std::round(safeClamp(fbH * (96.0f / 720.0f), 64.0f, 128.0f));
            float const exclX          = std::round((fbW - exclW) * 0.5f);
            out.nativeTopExclusionRect = RectF{exclX, 0.0f, exclW, exclH};
        } else {
            out.nativeTopExclusionRect = RectF{};
        }

        // Top-left compact capsule strictly left of nativeTopExclusionRect.x - 8*dp
        float const topH    = std::min(44.0f * dp, safeH);
        float const exclGap = 8.0f * dp;
        float const maxTopW = out.nativeTopExclusionRect.empty()
                                ? safeW
                                : std::max(0.0f, (out.nativeTopExclusionRect.x - exclGap) - out.safeRect.x - 1.0f);
        float const topW    = std::min(safeW, maxTopW);
        out.topChromeRect   = RectF{out.safeRect.x, out.safeRect.y, topW, topH};

        float const workTop      = out.topChromeRect.bottom();
        float const workH        = std::max(0.0f, out.safeRect.bottom() - workTop);
        float const gestureInset = std::round(std::min(12.0f * dp, safeH));
        float const bottomAnchor = out.safeRect.bottom() - gestureInset;
        float const usableH      = std::max(0.0f, bottomAnchor - workTop);

        if (input.inspectorOpen) {
            float const sheetRatio    = sanitizePositive(input.uiMetrics.sideSheetRatio, 0.38f);
            float const sheetW        = safeClamp(safeW * sheetRatio, 0.0f, safeW);
            out.inspectorPresentation = SurfacePresentation::SideSheet;
            out.inspectorRect         = RectF{out.safeRect.right() - sheetW, workTop, sheetW, workH};
        } else {
            out.inspectorPresentation = SurfacePresentation::Hidden;
            out.inspectorRect         = RectF{};
        }

        if (input.focusCleanMode) {
            out.timelinePresentation = SurfacePresentation::Hidden;
            out.timelineRect         = RectF{};
            out.showOverviewMinimap  = false;
            out.timelineTrackLimit   = 0;
        } else if (input.multiTrackOpen) {
            float const sheetH       = safeClamp(std::round(safeH * 0.50f), 0.0f, usableH);
            out.timelinePresentation = SurfacePresentation::BottomSheet;
            out.showOverviewMinimap  = true;
            out.timelineTrackLimit   = 3;
            out.timelineRect         = RectF{out.safeRect.x, bottomAnchor - sheetH, safeW, sheetH};
        } else {
            float const dockH        = std::min(std::round(42.0f * dp), usableH);
            out.timelinePresentation = SurfacePresentation::FloatingPill;
            out.showOverviewMinimap  = false;
            out.timelineTrackLimit   = 1;
            out.timelineRect         = RectF{out.safeRect.x, bottomAnchor - dockH, safeW, dockH};
        }

        return out;
    }

    // Shared desktop chrome for Medium, Expanded, Large, ExtraLarge
    out.showMenuBar                = true;
    out.showStatusBar              = false;
    out.statusBarRect              = RectF{};
    out.showInspectorRail          = false;
    out.inspectorRailRect          = RectF{};
    out.contextStripRect           = RectF{};
    out.jogWheelRect               = RectF{};
    out.nativeTopExclusionRect     = RectF{};
    out.hideNativeMovementControls = false;
    out.showOverviewMinimap        = false;
    out.useFixedCenterPlayhead     = false;
    out.showVirtualCameraRig =
        input.uiMetrics.isTouch() && input.uiMetrics.showVirtualJoystick && !input.focusCleanMode;

    float const menuBarH = std::min(std::round(28.0f * scale), safeH);
    out.topChromeRect    = RectF{out.safeRect.x, out.safeRect.y, safeW, menuBarH};

    float const workY = out.topChromeRect.bottom();
    float const workH = std::max(0.0f, out.safeRect.bottom() - workY);

    if (out.layoutClass == LayoutClass::Medium) {
        out.timelinePresentation = SurfacePresentation::DockedPane;
        out.timelineTrackLimit   = 2;

        float const maxTlH  = workH * 0.45f;
        float const minTlH  = std::min(150.0f * scale, maxTlH);
        float const hiTlH   = std::min(192.0f * scale, maxTlH);
        float const tlRatio = safeClamp(sanitizePositive(input.timelineHeightRatio, 0.281f), 0.16f, 0.45f);
        float const tlH     = safeClamp(std::round(workH * tlRatio), minTlH, hiTlH);
        out.timelineRect    = RectF{out.safeRect.x, out.safeRect.bottom() - tlH, safeW, tlH};

        float const upperH     = std::max(0.0f, workH - tlH);
        float const transportH = std::min(std::round(40.0f * scale), upperH);
        float const vpH        = std::max(0.0f, upperH - transportH);
        out.viewportRect       = RectF{out.safeRect.x, workY, safeW, vpH};
        out.transportBarRect   = RectF{out.safeRect.x, out.viewportRect.bottom(), safeW, transportH};
        out.framing16x9Rect    = computeCenteredAspectRect(out.viewportRect, aspect);

        if (input.inspectorOpen) {
            float const minDrawerW    = safeW * 0.30f;
            float const maxDrawerW    = safeW * 0.44f;
            float const drawerW       = std::min(safeClamp(310.0f * scale, minDrawerW, maxDrawerW), safeW);
            out.inspectorPresentation = SurfacePresentation::OverlayDrawer;
            out.inspectorRect         = RectF{out.safeRect.right() - drawerW, workY, drawerW, upperH};
        } else {
            out.inspectorPresentation = SurfacePresentation::Hidden;
            out.inspectorRect         = RectF{};
        }
        return out;
    }

    // Expanded / Large / ExtraLarge
    out.timelinePresentation = SurfacePresentation::DockedPane;
    out.timelineTrackLimit   = 0;

    float const maxTlH  = workH * 0.55f;
    float const minTlH  = std::min(150.0f * scale, maxTlH);
    float const tlRatio = safeClamp(sanitizePositive(input.timelineHeightRatio, 0.281f), 0.16f, 0.55f);
    float const tlH     = safeClamp(std::round(workH * tlRatio), minTlH, maxTlH);
    out.timelineRect    = RectF{out.safeRect.x, out.safeRect.bottom() - tlH, safeW, tlH};

    float const upperH = std::max(0.0f, workH - tlH);

    if (input.inspectorOpen) {
        float const fallbackRatio = sanitizePositive(input.uiMetrics.drawerWidthRatio, 0.215f);
        float const inspRatio     = safeClamp(sanitizePositive(input.inspectorWidthRatio, fallbackRatio), 0.16f, 0.42f);
        float const availW        = safeW;
        bool const  isLargeOrXl = (out.layoutClass == LayoutClass::Large || out.layoutClass == LayoutClass::ExtraLarge);
        float const maxInspW =
            isLargeOrXl ? std::min(440.0f * scale, availW * 0.36f) : std::min(420.0f * scale, availW * 0.42f);
        float const minInspW      = std::min((isLargeOrXl ? 280.0f : 260.0f) * scale, maxInspW);
        float const inspW         = safeClamp(safeW * inspRatio, minInspW, maxInspW);
        out.inspectorPresentation = SurfacePresentation::DockedPane;
        out.inspectorRect         = RectF{out.safeRect.right() - inspW, workY, inspW, upperH};
    } else {
        out.inspectorPresentation = SurfacePresentation::Hidden;
        out.inspectorRect         = RectF{};
    }

    float const vpW        = std::max(0.0f, safeW - out.inspectorRect.w);
    float const transportH = std::min(std::round(40.0f * scale), upperH);
    float const vpH        = std::max(0.0f, upperH - transportH);
    out.viewportRect       = RectF{out.safeRect.x, workY, vpW, vpH};
    out.transportBarRect   = RectF{out.safeRect.x, out.viewportRect.bottom(), vpW, transportH};
    out.framing16x9Rect    = computeCenteredAspectRect(out.viewportRect, aspect);
    return out;
}

} // namespace playback::core::ui
