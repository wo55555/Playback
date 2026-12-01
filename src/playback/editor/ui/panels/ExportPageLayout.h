#pragma once

#include <algorithm>
#include <span>
#include <vector>

// Layout decisions of the export page, kept free of ImGui so they can be tested. All widths are in pixels.
namespace playback::editor::ui::export_layout {

struct RowLayout {
    float labelWidth{};
    // The label goes above the control instead of beside it.
    bool stacked{};
};

// The label column is the widest label plus labelPad, at least minLabel and at most maxLabelShare of the row.
// The row stacks only when the control column left beside it would be narrower than minControl.
[[nodiscard]] inline RowLayout rowLayout(
    float width,
    float widestLabel,
    float minLabel,
    float minControl,
    float labelPad      = 8.0f,
    float maxLabelShare = 0.38f
) {
    float const column = std::clamp(widestLabel + labelPad, minLabel, std::max(minLabel, width * maxLabelShare));
    return {column, width - column < minControl};
}

// Widths of segments sharing one row: equal when every text plus pad fits that way, otherwise each segment's text
// plus pad with the rest shared out evenly. Empty when the texts do not fit in one row at all.
[[nodiscard]] inline std::vector<float>
segmentWidths(std::span<float const> textWidths, float pad, float gap, float width) {
    if (textWidths.empty()) return {};
    auto const  count  = static_cast<float>(textWidths.size());
    float const usable = width - gap * (count - 1.0f);
    float       need   = 0.0f;
    float       widest = 0.0f;
    for (float const text : textWidths) {
        need   += text + pad;
        widest  = std::max(widest, text + pad);
    }
    if (need > usable) return {};
    float const              equal = usable / count;
    float const              extra = (usable - need) / count;
    std::vector<float>       widths;
    for (float const text : textWidths) widths.push_back(widest <= equal ? equal : text + pad + extra);
    return widths;
}

// The line each chip lands on when chips flow left to right and wrap at width. A chip wider than the row gets a
// line of its own.
[[nodiscard]] inline std::vector<int> flowLines(std::span<float const> widths, float gap, float width) {
    std::vector<int> lines;
    int              line  = 0;
    float            used  = 0.0f;
    bool             first = true;
    for (float const w : widths) {
        if (!first && used + gap + w > width) {
            ++line;
            first = true;
        }
        used  = first ? w : used + gap + w;
        first = false;
        lines.push_back(line);
    }
    return lines;
}

} // namespace playback::editor::ui::export_layout
