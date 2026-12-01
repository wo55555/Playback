#pragma once

#include <algorithm>
#include <cmath>
#include <optional>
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

// Puts a scroll position back once the page is drawn again after it was away: another inspector page, or the export,
// which swaps the editor for the progress screen. On the first frames back the cards are new child windows without
// their height, the area is too short to hold the position and ImGui clamps the scroll, so the position is set only
// on frames where the area can hold it, until the scroll reads it back.
struct ScrollKeeper {
    static constexpr int Attempts  = 30;
    static constexpr int MaxFrames = 120;

    float saved{};
    int   attempts{};
    int   frames{};

    void arm() {
        if (saved > 0.5f) {
            attempts = Attempts;
            frames   = MaxFrames;
        }
    }
    void               cancel() { attempts = 0; }
    [[nodiscard]] bool restoring() const { return attempts > 0; }

    // Once a frame the area is drawn, before anything moves its scroll. Returns the scroll to set this frame, if any.
    std::optional<float> frame(float scroll, float scrollMax) {
        if (attempts > 0 && (std::abs(scroll - saved) < 1.0f || --frames < 0)) attempts = 0;
        if (attempts <= 0) {
            saved = scroll;
            return std::nullopt;
        }
        if (scrollMax + 1.0f < saved) return std::nullopt;
        --attempts;
        return saved;
    }
};

} // namespace playback::editor::ui::export_layout
