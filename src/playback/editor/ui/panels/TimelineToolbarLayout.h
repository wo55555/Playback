#pragma once

#include <algorithm>

// How the timeline toolbar fits its width, kept free of ImGui so it can be tested. All widths are in pixels.
namespace playback::editor::ui::timeline_toolbar {

struct GroupWidths {
    // Leading padding plus the current time.
    float timecode{};
    // The "  /  total" part after the current time.
    float total{};
    // Transport buttons, speed chip, and fullscreen preview toggle.
    float play{};
    float inOut{};
    float history{};
    float snap{};
    // One divider with the gap on each side.
    float separator{};
    // Padding after the last group.
    float edge{};
};

struct Fit {
    bool showTotal{};
    // 2 puts in/out, undo/redo and snap on a second row, right-aligned.
    int   rows{1};
    float playX{};
    float rightX{};
    bool  leftDivider{};
    bool  rightDivider{};
};

[[nodiscard]] inline float leftWidth(GroupWidths const& w, bool showTotal) {
    return w.timecode + (showTotal ? w.total : 0.0f);
}

// in/out | undo/redo | snap, including the right edge padding.
[[nodiscard]] inline float rightWidth(GroupWidths const& w) {
    return w.inOut + w.separator + w.history + w.separator + w.snap + w.edge;
}

// Keeps the transport controls centered beneath the viewport while fitting timecode on the left and editing utilities
// on the right. Drops total duration before wrapping the right zone to a second row.
[[nodiscard]] inline Fit fit(float available, GroupWidths const& w) {
    float const rightW      = rightWidth(w);
    auto const  solveOneRow = [&](bool showTotal) -> Fit {
        float const leftW    = leftWidth(w, showTotal);
        float const rightX   = available - rightW;
        float const minPlayX = leftW + w.separator;
        float const maxPlayX = rightX - w.separator - w.play;
        float const playX    = std::clamp((available - w.play) * 0.5f, minPlayX, std::max(minPlayX, maxPlayX));
        return {
            showTotal,
            1,
            playX,
            rightX,
            (playX - leftW) < w.separator * 2.0f,
            (rightX - (playX + w.play)) < w.separator * 2.0f
        };
    };
    if (leftWidth(w, true) + w.separator + w.play + w.separator + rightW <= available) return solveOneRow(true);
    if (leftWidth(w, false) + w.separator + w.play + w.separator + rightW <= available) return solveOneRow(false);

    bool const  showTotal = leftWidth(w, true) + w.separator + w.play + w.edge <= available;
    float const leftW     = leftWidth(w, showTotal);
    float const minPlayX  = leftW + w.separator;
    float const maxPlayX  = std::max(minPlayX, available - w.edge - w.play);
    float const playX     = std::clamp((available - w.play) * 0.5f, minPlayX, maxPlayX);
    float const rightX    = std::max(0.0f, available - rightW);
    return {showTotal, 2, playX, rightX, (playX - leftW) < w.separator * 2.0f, false};
}

} // namespace playback::editor::ui::timeline_toolbar
