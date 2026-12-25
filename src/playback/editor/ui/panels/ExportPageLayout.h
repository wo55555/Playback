#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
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
    static constexpr int Attempts      = 30;
    static constexpr int MaxWaitFrames = 600;
    // Drawn frames a hold lasts when nothing arms the restore, such as an export that did not start.
    static constexpr int HoldFrames = 10;

    struct Outcome {
        float wanted{};
        float scroll{};
        float scrollMax{};
        bool  restored{};
        int   attempts{};
        int   waited{};
    };

    float                  saved{};
    bool                   active{};
    int                    attempts{};
    int                    waited{};
    int                    held{};
    std::optional<Outcome> outcome;

    // Keeps the saved position while the page goes away, so frames drawn on the way out cannot replace it.
    void hold() { held = HoldFrames; }
    // Starts a restore; false when there is nothing to put back.
    bool arm() {
        held = 0;
        if (saved <= 0.5f) return false;
        active   = true;
        attempts = 0;
        waited   = 0;
        return true;
    }
    void cancel() {
        active = false;
        held   = 0;
    }
    void setUserScroll(float scroll) {
        cancel();
        saved = scroll;
    }
    [[nodiscard]] bool restoring() const { return active; }

    // Once a frame the area is drawn, before anything moves its scroll. Returns the scroll to set this frame, if any.
    std::optional<float> frame(float scroll, float scrollMax) {
        if (active) {
            bool const restored = std::abs(scroll - saved) < 1.0f;
            if (restored || attempts >= Attempts || waited >= MaxWaitFrames) {
                active  = false;
                outcome = Outcome{saved, scroll, scrollMax, restored, attempts, waited};
            }
        }
        if (!active) {
            if (held > 0) --held;
            else saved = scroll;
            return std::nullopt;
        }
        if (scrollMax + 1.0f < saved) {
            ++waited;
            return std::nullopt;
        }
        ++attempts;
        return saved;
    }
};

// A finger drag arrives as a left-button drag, and the cards area does not scroll with the mouse. Tracks one press:
// after the finger has moved threshold pixels vertically from where it went down, each frame returns how far it moved
// since the previous frame. A press that starts on a control (itemActive before the drag engages) never scrolls.
// Release clears the press, so the next one starts over.
struct DragScroll {
    static constexpr float DefaultThresholdDp = 8.0f;

    explicit DragScroll(float thresholdDp = DefaultThresholdDp) : mThresholdDp(thresholdDp) {}

    // dragActive is the button still being down. scale turns the dp threshold into pixels. Returns this frame's
    // vertical delta once engaged, otherwise 0.
    [[nodiscard]] float update(bool dragActive, float mouseY, bool itemActive, float scale = 1.0f) {
        if (!dragActive) {
            mTracking = false;
            mEngaged  = false;
            return 0.0f;
        }
        if (!mTracking) {
            if (itemActive) return 0.0f;
            mTracking = true;
            mEngaged  = false;
            mOriginY  = mouseY;
            mLastY    = mouseY;
            return 0.0f;
        }
        float const delta = mouseY - mLastY;
        mLastY            = mouseY;
        if (!mEngaged) {
            if (itemActive) return 0.0f;
            if (std::abs(mouseY - mOriginY) < mThresholdDp * scale) return 0.0f;
            mEngaged = true;
        }
        return delta;
    }

    [[nodiscard]] bool engaged() const { return mEngaged; }

private:
    float mThresholdDp;
    bool  mTracking{};
    bool  mEngaged{};
    float mOriginY{};
    float mLastY{};
};

// Tells when the page is drawn again after it was away. Another page leaves a gap in the frame count. An export
// need not: its progress screen can stop the editor's frames, so the page may come back on the next frame number in
// the same state it left in, Completed after Completed. An export started from the page therefore also counts as
// over once the state or the output path differs from when it started, or after a pause in wall-clock time.
struct ResumeWatch {
    static constexpr double PauseSeconds = 0.25;
    static constexpr int    StartFrames  = 10;

    int         lastFrame{-1};
    double      lastSeconds{};
    int         lastState{};
    bool        pending{};
    int         pendingFrames{};
    int         startState{};
    std::size_t startOutput{};
    // Whether the last resume ended an export.
    bool afterExport{};

    void startExport(int state, std::size_t output) {
        pending       = true;
        pendingFrames = 0;
        startState    = state;
        startOutput   = output;
    }
    // Once a frame the page is drawn; true when it is back after being away.
    bool update(int frame, double seconds, int state, std::size_t output) {
        bool const seen     = lastFrame >= 0;
        bool const paused   = seen && seconds - lastSeconds > PauseSeconds;
        bool const away     = seen && frame - lastFrame > 1;
        bool const changed  = seen && state != lastState;
        bool const exported = pending && (state != startState || output != startOutput || paused);
        afterExport         = changed || exported || (pending && away);
        if (pending && (afterExport || ++pendingFrames > StartFrames)) pending = false;
        lastFrame   = frame;
        lastSeconds = seconds;
        lastState   = state;
        return away || changed || exported;
    }
};

} // namespace playback::editor::ui::export_layout
