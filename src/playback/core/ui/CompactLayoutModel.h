#pragma once

#include "playback/core/ui/DisplayMetrics.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace playback::core::ui {

enum class CompactTopBarDensity : uint8_t { FullLabels, CompactLabels, IconOnly };

[[nodiscard]] constexpr CompactTopBarDensity resolveTopBarDensity(float logicalWidthDp) noexcept {
    if (logicalWidthDp >= 860.0f) {
        return CompactTopBarDensity::FullLabels;
    }
    if (logicalWidthDp >= 620.0f) {
        return CompactTopBarDensity::CompactLabels;
    }
    return CompactTopBarDensity::IconOnly;
}

enum class TimelineSheetDetent : uint8_t { Collapsed, Compact, Expanded };

[[nodiscard]] constexpr float detentHeightRatio(TimelineSheetDetent detent, float safeHeightDp) noexcept {
    switch (detent) {
    case TimelineSheetDetent::Compact:
        return (safeHeightDp >= 520.0f) ? 0.34f : 0.38f;
    case TimelineSheetDetent::Expanded:
        return (safeHeightDp >= 520.0f) ? 0.54f : 0.58f;
    case TimelineSheetDetent::Collapsed:
    default:
        return 0.0f;
    }
}

[[nodiscard]] constexpr TimelineSheetDetent snapTimelineDetent(float dragHeightRatio) noexcept {
    if (dragHeightRatio >= 0.44f) {
        return TimelineSheetDetent::Expanded;
    }
    if (dragHeightRatio >= 0.16f) {
        return TimelineSheetDetent::Compact;
    }
    return TimelineSheetDetent::Collapsed;
}

struct CompactSafeRect {
    float minX{0.0f};
    float minY{0.0f};
    float width{1.0f};
    float height{1.0f};
};

[[nodiscard]] constexpr CompactSafeRect
computeSafeAreaRect(SafeAreaInsets const& insets, float displayWidth, float displayHeight) noexcept {
    float const safeW = (displayWidth >= 1.0f) ? displayWidth : 1.0f;
    float const safeH = (displayHeight >= 1.0f) ? displayHeight : 1.0f;

    float const rawLeft   = (insets.left > 0.0f) ? insets.left : 0.0f;
    float const rawTop    = (insets.top > 0.0f) ? insets.top : 0.0f;
    float const rawRight  = (insets.right > 0.0f) ? insets.right : 0.0f;
    float const rawBottom = (insets.bottom > 0.0f) ? insets.bottom : 0.0f;

    float const minX          = (rawLeft < safeW - 1.0f) ? rawLeft : (safeW - 1.0f);
    float const minY          = (rawTop < safeH - 1.0f) ? rawTop : (safeH - 1.0f);
    float const availW        = safeW - minX;
    float const availH        = safeH - minY;
    float const clampedRight  = (rawRight < availW - 1.0f) ? rawRight : (availW - 1.0f);
    float const clampedBottom = (rawBottom < availH - 1.0f) ? rawBottom : (availH - 1.0f);

    return CompactSafeRect{
        .minX   = minX,
        .minY   = minY,
        .width  = availW - clampedRight,
        .height = availH - clampedBottom,
    };
}

struct CompactWorkspaceInput {
    CompactSafeRect     safe{};
    float               dpiScale{1.0f};
    float               uiScale{1.0f};
    float               minHitPx{44.0f};
    float               drawerWidthRatio{0.40f};
    TimelineSheetDetent timelineDetent{TimelineSheetDetent::Collapsed};
    float               customTimelineRatio{-1.0f};
    bool                showMiniScrubber{true};
};

struct CompactWorkspaceLayout {
    CompactTopBarDensity topBarDensity{CompactTopBarDensity::FullLabels};
    float                topBarHeight{44.0f};
    float                sheetHandleHeight{16.0f};
    float                miniScrubberHeight{26.0f};
    float                transportHeight{48.0f};
    float                dockTotalHeight{74.0f};
    float                timelineHeight{0.0f};
    float                viewportHeight{1.0f};
    float                drawerWidth{360.0f};
    float                topBarY{0.0f};
    float                viewportY{0.0f};
    float                dockY{0.0f};
    float                timelineY{0.0f};
};

[[nodiscard]] inline CompactWorkspaceLayout computeCompactWorkspaceLayout(CompactWorkspaceInput const& in) noexcept {
    float const dp       = (in.dpiScale > 0.25f) ? in.dpiScale : 1.0f;
    float const uiScale  = (in.uiScale > 0.25f) ? in.uiScale : 1.0f;
    float const safeW    = (in.safe.width >= 1.0f) ? in.safe.width : 1.0f;
    float const safeH    = (in.safe.height >= 1.0f) ? in.safe.height : 1.0f;
    float const logicalW = safeW / dp;
    float const logicalH = safeH / dp;

    CompactWorkspaceLayout out{};
    out.topBarDensity = resolveTopBarDensity(logicalW);
    out.topBarHeight =
        std::clamp(in.minHitPx + 4.0f * uiScale, 36.0f * uiScale, std::max(36.0f * uiScale, safeH * 0.14f));
    out.sheetHandleHeight  = std::round(14.0f * uiScale);
    out.miniScrubberHeight = (in.showMiniScrubber && in.timelineDetent == TimelineSheetDetent::Collapsed)
                               ? std::round(24.0f * uiScale)
                               : 0.0f;
    out.transportHeight =
        std::clamp(in.minHitPx + 4.0f * uiScale, 36.0f * uiScale, std::max(36.0f * uiScale, safeH * 0.15f));
    out.dockTotalHeight = out.sheetHandleHeight + out.miniScrubberHeight + out.transportHeight;

    if (in.timelineDetent == TimelineSheetDetent::Collapsed) {
        out.timelineHeight = 0.0f;
    } else {
        float const ratio  = (in.customTimelineRatio > 0.0f) ? std::clamp(in.customTimelineRatio, 0.22f, 0.62f)
                                                             : detentHeightRatio(in.timelineDetent, logicalH);
        float const maxTl  = std::max(1.0f, (safeH - out.topBarHeight - out.dockTotalHeight) * 0.65f);
        out.timelineHeight = std::clamp(safeH * ratio, std::min(140.0f * uiScale, maxTl), maxTl);
    }

    out.viewportHeight = std::max(1.0f, safeH - out.topBarHeight - out.dockTotalHeight - out.timelineHeight);
    out.topBarY        = in.safe.minY;
    out.viewportY      = out.topBarY + out.topBarHeight;
    out.dockY          = out.viewportY + out.viewportHeight;
    out.timelineY      = out.dockY + out.dockTotalHeight;

    if (logicalW < 520.0f) {
        out.drawerWidth = std::clamp(safeW * 0.88f, std::min(260.0f * uiScale, safeW), safeW);
    } else {
        out.drawerWidth = std::clamp(
            safeW * in.drawerWidthRatio,
            std::min(300.0f * uiScale, safeW * 0.88f),
            std::min(460.0f * uiScale, safeW * 0.88f)
        );
    }

    return out;
}

[[nodiscard]] inline int miniScrubberTickFromX(float x, float trackMinX, float trackMaxX, int totalTicks) noexcept {
    if (totalTicks <= 0 || !std::isfinite(x) || !std::isfinite(trackMinX) || !std::isfinite(trackMaxX)
        || trackMaxX <= trackMinX) {
        return 0;
    }
    float const t    = std::clamp((x - trackMinX) / (trackMaxX - trackMinX), 0.0f, 1.0f);
    int const   tick = static_cast<int>(std::lround(t * static_cast<float>(totalTicks)));
    return std::clamp(tick, 0, totalTicks);
}

[[nodiscard]] inline float miniScrubberXFromTick(int tick, float trackMinX, float trackMaxX, int totalTicks) noexcept {
    if (!std::isfinite(trackMinX)) {
        return 0.0f;
    }
    if (totalTicks <= 0 || !std::isfinite(trackMaxX) || trackMaxX <= trackMinX) {
        return trackMinX;
    }
    int const   clampedTick = std::clamp(tick, 0, totalTicks);
    float const t           = static_cast<float>(clampedTick) / static_cast<float>(totalTicks);
    return std::clamp(trackMinX + t * (trackMaxX - trackMinX), trackMinX, trackMaxX);
}

} // namespace playback::core::ui
