#pragma once

#include "playback/exporting/ExportPageModel.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/state/editing/models/SelectionModel.h"

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

// Text for the status bar's three segments, kept free of ImGui and translations so it can be tested.
namespace playback::editor::ui::status_bar {

struct SelectionCounts {
    std::size_t keyframes{};
    std::size_t cuts{};
    std::size_t clips{};
    std::size_t audioClips{};
    std::size_t markers{};
    std::size_t transitions{};
    std::size_t cameras{};
    std::size_t tracks{};
};

[[nodiscard]] SelectionCounts countSelection(state::editing::model::SelectionModel const& selection);

struct SummaryPart {
    char const* langKey{};
    std::size_t count{};
};

inline constexpr std::size_t kMaxSummaryParts = 3;

// Non-empty kinds in a fixed order (keyframes, cuts, clips, audio clips, markers, transitions, cameras, tracks),
// at most kMaxSummaryParts of them.
[[nodiscard]] std::vector<SummaryPart> selectionSummary(SelectionCounts const& counts);

// Joins translated parts with " · ".
[[nodiscard]] std::string joinParts(std::vector<std::string> const& parts);

enum class ExportStatusKind { Unavailable, Ready, Blocked, Export };
enum class Tone { Dim, Normal, Accent, Success, Error };

struct ExportStatusText {
    ExportStatusKind kind{ExportStatusKind::Unavailable};
    // Ready: the readiness summary goes into langKey's placeholder. Blocked: langKey is the full reason.
    char const* langKey{};
    std::string summary;
    // Shown after the export state while an export runs; -1 when there is none.
    int  percent{-1};
    Tone tone{Tone::Dim};
    bool opensExportPage{};
};

[[nodiscard]] ExportStatusText exportStatusText(
    exporting::ExportState            state,
    int                               percent,
    bool                              exportAvailable,
    exporting::ExportReadiness const& readiness
);

// Export issue keys may be relative to playback.refactorEditor.export.
[[nodiscard]] std::string fullLangKey(std::string_view key);

// The reason as one short status line: drops a trailing sentence stop.
[[nodiscard]] std::string shortReason(std::string_view reason);

struct SegmentWidths {
    float left{};
    float middle{};
    float right{};
};

// Fits the three segments into avail with gap between visible ones. The right segment keeps its width; the middle
// one shrinks first, then the left.
[[nodiscard]] SegmentWidths fitSegments(float avail, float gap, float left, float middle, float right);

// Cuts UTF-8 text to maxWidth, ending in "…"; empty when not even "…" fits.
[[nodiscard]] std::string
elide(std::string_view text, float maxWidth, std::function<float(std::string_view)> const& measure);

} // namespace playback::editor::ui::status_bar
