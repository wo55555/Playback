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
        out.gridColumns      = (safeWidthDp < 440.0f) ? 1 : ((safeWidthDp < 600.0f) ? 2 : 3);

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
        out.showInspectorRail      = false;
        out.showOverviewMinimap    = false;
        out.useFixedCenterPlayhead = true;
        out.showVirtualCameraRig = input.uiMetrics.showVirtualJoystick && !input.focusCleanMode && !input.inspectorOpen
                                && !input.multiTrackOpen;

        out.viewportRect    = RectF{0.0f, 0.0f, fbW, fbH};
        out.framing16x9Rect = computeCenteredAspectRect(out.viewportRect, aspect);

        float const topH  = std::min(44.0f * dp, safeH);
        out.topChromeRect = RectF{out.safeRect.x, out.safeRect.y, safeW, topH};

        float const workTop = out.topChromeRect.bottom();
        float const workH   = std::max(0.0f, out.safeRect.bottom() - workTop);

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
            out.contextStripRect     = RectF{};
            out.timelineTrackLimit   = 0;
        } else if (input.multiTrackOpen) {
            float const sheetRatio   = sanitizePositive(input.uiMetrics.multiTrackSheetRatio, 0.52f);
            float const sheetH       = safeClamp(safeH * sheetRatio, 0.0f, workH);
            out.timelinePresentation = SurfacePresentation::BottomSheet;
            out.timelineTrackLimit   = 3;
            out.timelineRect         = RectF{out.safeRect.x, out.safeRect.bottom() - sheetH, safeW, sheetH};

            float const stripH   = std::min(36.0f * dp, std::max(0.0f, out.timelineRect.y - workTop));
            out.contextStripRect = RectF{out.safeRect.x, out.timelineRect.y - stripH, safeW, stripH};
        } else {
            float const dockH      = std::min(64.0f * dp, workH);
            float const stripH     = std::min(36.0f * dp, std::max(0.0f, workH - dockH));
            float const availSpanW = input.inspectorOpen ? std::max(0.0f, safeW - out.inspectorRect.w) : safeW;
            float const pillW = std::min(availSpanW, std::max(availSpanW * 0.76f, std::min(availSpanW, 480.0f * dp)));
            float const pillX = out.safeRect.x + 0.5f * (availSpanW - pillW);
            out.timelinePresentation = SurfacePresentation::FloatingPill;
            out.timelineTrackLimit   = 1;
            out.timelineRect         = RectF{pillX, out.safeRect.bottom() - dockH, pillW, dockH};
            out.contextStripRect     = RectF{pillX, out.timelineRect.y - stripH, pillW, stripH};
        }

        if (input.jogWheelOpen && !input.focusCleanMode) {
            float const margin = 12.0f * dp;
            float const rightEdge =
                input.inspectorOpen ? (out.inspectorRect.x - margin) : (out.safeRect.right() - margin);
            float const bottomEdge = (out.timelinePresentation == SurfacePresentation::BottomSheet)
                                       ? (out.timelineRect.y - margin)
                                       : (out.safeRect.bottom() - margin);
            float const maxJogW    = std::max(0.0f, rightEdge - out.safeRect.x);
            float const maxJogH    = std::max(0.0f, bottomEdge - workTop);
            float const jogSize    = std::min(120.0f * dp, std::min(maxJogW, maxJogH));
            if (jogSize > 0.0f) {
                out.jogWheelRect = RectF{rightEdge - jogSize, bottomEdge - jogSize, jogSize, jogSize};
            }
        }

        return out;
    }

    // Shared desktop chrome for Medium, Expanded, Large, ExtraLarge
    out.showMenuBar            = true;
    out.showStatusBar          = true;
    out.showInspectorRail      = true;
    out.showOverviewMinimap    = false;
    out.useFixedCenterPlayhead = false;
    out.showVirtualCameraRig =
        input.uiMetrics.isTouch() && input.uiMetrics.showVirtualJoystick && !input.focusCleanMode;

    float const menuBarH   = std::min(std::round(28.0f * scale), safeH);
    float const statusBarH = std::min(std::round(24.0f * scale), std::max(0.0f, safeH - menuBarH));
    out.topChromeRect      = RectF{out.safeRect.x, out.safeRect.y, safeW, menuBarH};
    out.statusBarRect      = RectF{out.safeRect.x, out.safeRect.bottom() - statusBarH, safeW, statusBarH};

    float const workY = out.topChromeRect.bottom();
    float const workH = std::max(0.0f, out.statusBarRect.y - workY);

    if (out.layoutClass == LayoutClass::Medium) {
        out.timelinePresentation = SurfacePresentation::DockedPane;
        out.timelineTrackLimit   = 2;

        float const maxTlH  = workH * 0.45f;
        float const minTlH  = std::min(150.0f * scale, maxTlH);
        float const hiTlH   = std::min(192.0f * scale, maxTlH);
        float const tlRatio = safeClamp(sanitizePositive(input.timelineHeightRatio, 0.26f), 0.16f, 0.45f);
        float const tlH     = safeClamp(workH * tlRatio, minTlH, hiTlH);
        out.timelineRect    = RectF{out.safeRect.x, out.statusBarRect.y - tlH, safeW, tlH};

        float const upperH   = std::max(0.0f, workH - tlH);
        float const railBase = sanitizePositive(
            input.uiMetrics.iconRailWidthPx,
            input.uiMetrics.isTouch() ? (56.0f * dp) : (44.0f * scale)
        );
        float const railW     = std::min(railBase, safeW * 0.15f);
        out.inspectorRailRect = RectF{out.safeRect.right() - railW, workY, railW, upperH};

        float const vpW     = std::max(0.0f, safeW - railW);
        out.viewportRect    = RectF{out.safeRect.x, workY, vpW, upperH};
        out.framing16x9Rect = computeCenteredAspectRect(out.viewportRect, aspect);

        if (input.inspectorOpen) {
            float const minDrawerW    = safeW * 0.30f;
            float const maxDrawerW    = safeW * 0.44f;
            float const drawerW       = std::min(safeClamp(310.0f * scale, minDrawerW, maxDrawerW), vpW);
            out.inspectorPresentation = SurfacePresentation::OverlayDrawer;
            out.inspectorRect         = RectF{out.inspectorRailRect.x - drawerW, workY, drawerW, upperH};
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
    float const tlRatio = safeClamp(sanitizePositive(input.timelineHeightRatio, 0.26f), 0.16f, 0.55f);
    float const tlH     = safeClamp(workH * tlRatio, minTlH, maxTlH);
    out.timelineRect    = RectF{out.safeRect.x, out.statusBarRect.y - tlH, safeW, tlH};

    float const upperH    = std::max(0.0f, workH - tlH);
    float const railBase  = sanitizePositive(input.uiMetrics.iconRailWidthPx, 44.0f * scale);
    float const railW     = std::min(railBase, safeW * 0.15f);
    out.inspectorRailRect = RectF{out.safeRect.right() - railW, workY, railW, upperH};

    if (input.inspectorOpen) {
        float const fallbackRatio = sanitizePositive(input.uiMetrics.drawerWidthRatio, 0.235f);
        float const inspRatio     = safeClamp(sanitizePositive(input.inspectorWidthRatio, fallbackRatio), 0.16f, 0.42f);
        float const availW        = std::max(0.0f, safeW - railW);
        bool const  isLargeOrXl = (out.layoutClass == LayoutClass::Large || out.layoutClass == LayoutClass::ExtraLarge);
        float const maxInspW =
            isLargeOrXl ? std::min(440.0f * scale, availW * 0.36f) : std::min(420.0f * scale, availW * 0.42f);
        float const minInspW      = std::min((isLargeOrXl ? 280.0f : 260.0f) * scale, maxInspW);
        float const inspW         = safeClamp(safeW * inspRatio, minInspW, maxInspW);
        out.inspectorPresentation = SurfacePresentation::DockedPane;
        out.inspectorRect         = RectF{out.inspectorRailRect.x - inspW, workY, inspW, upperH};
    } else {
        out.inspectorPresentation = SurfacePresentation::Hidden;
        out.inspectorRect         = RectF{};
    }

    float const vpW     = std::max(0.0f, safeW - railW - out.inspectorRect.w);
    out.viewportRect    = RectF{out.safeRect.x, workY, vpW, upperH};
    out.framing16x9Rect = computeCenteredAspectRect(out.viewportRect, aspect);
    return out;
}

} // namespace playback::core::ui
