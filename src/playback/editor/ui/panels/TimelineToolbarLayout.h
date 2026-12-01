#pragma once

// How the timeline toolbar fits its width, kept free of ImGui so it can be tested. All widths are in pixels.
namespace playback::editor::ui::timeline_toolbar {

struct GroupWidths {
    // Leading padding plus the current time.
    float timecode{};
    // The "  /  total" part after the current time.
    float total{};
    // Transport buttons and the speed chip.
    float play{};
    float inOut{};
    float history{};
    float editLabelled{};
    float editIcons{};
    // Snap toggle and zoom chip.
    float utility{};
    // One divider with the gap on each side.
    float separator{};
    // Padding after the last group.
    float edge{};
};

struct Fit {
    bool editLabels{};
    bool showTotal{};
    // 2 puts undo/redo, edit and snap/zoom on a second row, right-aligned.
    int rows{1};
};

// timecode | play | in/out
[[nodiscard]] inline float leftWidth(GroupWidths const& w, bool showTotal) {
    return w.timecode + (showTotal ? w.total : 0.0f) + w.separator + w.play + w.separator + w.inOut;
}

// undo/redo | edit | snap/zoom, including the right edge padding.
[[nodiscard]] inline float rightWidth(GroupWidths const& w, bool editLabels) {
    return w.history + w.separator + (editLabels ? w.editLabelled : w.editIcons) + w.separator + w.utility + w.edge;
}

// On one row the halves need at least a divider between them. Space is given up in order: the gap between the
// halves, the edit labels, the total duration; only then does the right half wrap, and each row gets its text back
// if it fits there on its own.
[[nodiscard]] inline Fit fit(float available, GroupWidths const& w) {
    auto const fitsOneRow = [&](bool showTotal, bool editLabels) {
        return leftWidth(w, showTotal) + w.separator + rightWidth(w, editLabels) <= available;
    };
    if (fitsOneRow(true, true)) return {true, true, 1};
    if (fitsOneRow(true, false)) return {false, true, 1};
    if (fitsOneRow(false, false)) return {false, false, 1};
    return {rightWidth(w, true) <= available, leftWidth(w, true) <= available, 2};
}

} // namespace playback::editor::ui::timeline_toolbar
