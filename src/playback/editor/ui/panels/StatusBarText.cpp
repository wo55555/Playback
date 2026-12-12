#include "StatusBarText.h"

#include <algorithm>

namespace playback::editor::ui::status_bar {

namespace model = state::editing::model;

SelectionCounts countSelection(model::SelectionModel const& selection) {
    SelectionCounts counts;
    counts.keyframes = selection.keyframeCount();
    counts.cuts      = selection.clipCutCount();
    if (counts.keyframes == 0 && selection.getAs<model::SelectedKeyframe>()) counts.keyframes = 1;
    if (counts.cuts == 0 && selection.getAs<model::SelectedClipCut>()) counts.cuts = 1;
    if (selection.getAs<model::SelectedSpeedKeyframe>() || selection.getAs<model::SelectedFreezeKeyframe>()
        || selection.getAs<model::SelectedTimelapseKeyframe>() || selection.getAs<model::SelectedTimeOfDayKeyframe>()
        || selection.getAs<model::SelectedWeatherKeyframe>()) {
        counts.keyframes += 1;
    }
    if (auto const* keys = selection.getAs<model::SelectedTimeOfDayKeyframes>()) counts.keyframes += keys->ticks.size();
    if (auto const* keys = selection.getAs<model::SelectedWeatherKeyframes>()) counts.keyframes += keys->ticks.size();
    if (selection.getAs<model::SelectedClip>()) counts.clips = 1;
    if (selection.getAs<model::SelectedAudioClip>()) counts.audioClips = 1;
    if (selection.getAs<model::SelectedMarker>()) counts.markers = 1;
    if (selection.getAs<model::SelectedTransition>()) counts.transitions = 1;
    if (selection.getAs<model::SelectedCamera>()) counts.cameras = 1;
    if (selection.getAs<model::SelectedSpeedTrack>() || selection.getAs<model::SelectedFreezeTrack>()
        || selection.getAs<model::SelectedTimelapseTrack>() || selection.getAs<model::SelectedTimeOfDayTrack>()
        || selection.getAs<model::SelectedWeatherTrack>() || selection.getAs<model::SelectedAudioTrack>()) {
        counts.tracks = 1;
    }
    return counts;
}

std::vector<SummaryPart> selectionSummary(SelectionCounts const& counts) {
    std::vector<SummaryPart> parts;
    auto const               add = [&](std::size_t count, char const* one, char const* many) {
        if (count == 0 || parts.size() >= kMaxSummaryParts) return;
        parts.push_back({count == 1 ? one : many, count});
    };
    add(counts.keyframes,
        "playback.refactorEditor.status.selection.keyframeOne",
        "playback.refactorEditor.status.selection.keyframes");
    add(counts.cuts,
        "playback.refactorEditor.status.selection.cutOne",
        "playback.refactorEditor.status.selection.cuts");
    add(counts.clips, "playback.refactorEditor.status.selection.clip", "playback.refactorEditor.status.selection.clip");
    add(counts.audioClips,
        "playback.refactorEditor.status.selection.audioClip",
        "playback.refactorEditor.status.selection.audioClip");
    add(counts.markers,
        "playback.refactorEditor.status.selection.marker",
        "playback.refactorEditor.status.selection.marker");
    add(counts.transitions,
        "playback.refactorEditor.status.selection.transition",
        "playback.refactorEditor.status.selection.transition");
    add(counts.cameras,
        "playback.refactorEditor.status.selection.camera",
        "playback.refactorEditor.status.selection.camera");
    add(counts.tracks,
        "playback.refactorEditor.status.selection.track",
        "playback.refactorEditor.status.selection.track");
    return parts;
}

std::string joinParts(std::vector<std::string> const& parts) {
    std::string out;
    for (auto const& part : parts) {
        if (part.empty()) continue;
        if (!out.empty()) out += " · ";
        out += part;
    }
    return out;
}

ExportStatusText exportStatusText(
    exporting::ExportState            state,
    int                               percent,
    bool                              exportAvailable,
    exporting::ExportReadiness const& readiness
) {
    using exporting::ExportState;
    ExportStatusText out;
    if (state != ExportState::Idle) {
        bool const active   = exporting::isExportActive(state);
        out.kind            = ExportStatusKind::Export;
        out.percent         = active ? percent : -1;
        out.opensExportPage = !active && exportAvailable;
        switch (state) {
        case ExportState::Preparing:
            out.langKey = "playback.refactorEditor.export.state.preparing";
            break;
        case ExportState::Running:
            out.langKey = "playback.refactorEditor.export.state.running";
            break;
        case ExportState::Paused:
            out.langKey = "playback.refactorEditor.export.state.paused";
            break;
        case ExportState::Finalizing:
            out.langKey = "playback.refactorEditor.export.state.finalizing";
            break;
        case ExportState::Cancelling:
            out.langKey = "playback.refactorEditor.export.state.cancelling";
            break;
        case ExportState::Completed:
            out.langKey = "playback.refactorEditor.export.state.completed";
            break;
        case ExportState::Cancelled:
            out.langKey = "playback.refactorEditor.export.state.cancelled";
            break;
        case ExportState::Faulted:
            out.langKey = "playback.refactorEditor.export.state.faulted";
            break;
        case ExportState::Idle:
            break;
        }
        out.tone = state == ExportState::Completed ? Tone::Success
                 : state == ExportState::Faulted   ? Tone::Error
                 : state == ExportState::Cancelled ? Tone::Dim
                                                   : Tone::Accent;
        return out;
    }
    if (!exportAvailable) {
        out.langKey = "playback.refactorEditor.status.exportUnavailable";
        return out;
    }
    out.opensExportPage = true;
    out.summary         = readiness.summary;
    if (readiness.ready) {
        out.kind    = ExportStatusKind::Ready;
        out.langKey = "playback.refactorEditor.status.readyWith";
        out.tone    = Tone::Normal;
    } else if (readiness.issueLangKey) {
        out.kind    = ExportStatusKind::Blocked;
        out.langKey = readiness.issueLangKey;
    } else {
        out.kind    = ExportStatusKind::Unavailable;
        out.langKey = "playback.refactorEditor.status.exportUnavailable";
    }
    return out;
}

std::string fullLangKey(std::string_view key) {
    if (key.empty() || key.starts_with("playback.")) return std::string{key};
    return "playback.refactorEditor.export." + std::string{key};
}

std::string shortReason(std::string_view reason) {
    for (std::string_view stop : {std::string_view{"\xE3\x80\x82"}, std::string_view{"."}}) {
        if (reason.size() >= stop.size() && reason.substr(reason.size() - stop.size()) == stop) {
            reason.remove_suffix(stop.size());
            break;
        }
    }
    return std::string{reason};
}

SegmentWidths fitSegments(float avail, float gap, float left, float middle, float right) {
    SegmentWidths out;
    avail        = std::max(0.0f, avail);
    out.right    = std::min(std::max(0.0f, right), avail);
    float budget = avail - out.right - (out.right > 0.0f ? gap : 0.0f);
    left         = std::max(0.0f, left);
    middle       = std::max(0.0f, middle);
    if (left > 0.0f && middle > 0.0f) {
        if (left + gap + middle <= budget) return {left, middle, out.right};
        float const middleRoom = budget - left - gap;
        if (middleRoom > 0.0f) return {left, middleRoom, out.right};
    }
    // The middle is gone; the left takes what is left.
    out.left   = std::clamp(left > 0.0f ? left : 0.0f, 0.0f, std::max(0.0f, budget));
    out.middle = left > 0.0f ? 0.0f : std::clamp(middle, 0.0f, std::max(0.0f, budget));
    return out;
}

std::string elide(std::string_view text, float maxWidth, std::function<float(std::string_view)> const& measure) {
    if (measure(text) <= maxWidth) return std::string{text};
    std::string_view const ellipsis{"\xE2\x80\xA6"};
    float const            ellipsisW = measure(ellipsis);
    if (ellipsisW > maxWidth) return {};
    std::size_t end = text.size();
    while (end > 0) {
        do --end;
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80);
        if (measure(text.substr(0, end)) + ellipsisW <= maxWidth) break;
    }
    return std::string{text.substr(0, end)} + std::string{ellipsis};
}

} // namespace playback::editor::ui::status_bar
