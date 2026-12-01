#include "playback/editor/ui/panels/StatusBarText.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

namespace {

using namespace playback::editor::ui::status_bar;
using namespace playback::state::editing::model;
using playback::exporting::ExportReadiness;
using playback::exporting::ExportState;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

std::string_view key(SummaryPart const& part) { return part.langKey; }

void testSelectionSummary() {
    CHECK(selectionSummary({}).empty());

    SelectionCounts counts;
    counts.keyframes = 4;
    counts.cuts      = 1;
    auto parts       = selectionSummary(counts);
    CHECK(parts.size() == 2);
    CHECK(key(parts[0]) == "playback.refactorEditor.status.selection.keyframes" && parts[0].count == 4);
    CHECK(key(parts[1]) == "playback.refactorEditor.status.selection.cutOne" && parts[1].count == 1);

    counts           = {};
    counts.keyframes = 1;
    counts.cuts      = 3;
    counts.clips     = 1;
    counts.markers   = 1;
    counts.tracks    = 1;
    parts            = selectionSummary(counts);
    CHECK(parts.size() == kMaxSummaryParts);
    CHECK(key(parts[0]) == "playback.refactorEditor.status.selection.keyframeOne");
    CHECK(key(parts[1]) == "playback.refactorEditor.status.selection.cuts");
    CHECK(key(parts[2]) == "playback.refactorEditor.status.selection.clip");

    counts            = {};
    counts.audioClips = 1;
    counts.cameras    = 1;
    parts             = selectionSummary(counts);
    CHECK(parts.size() == 2);
    CHECK(key(parts[0]) == "playback.refactorEditor.status.selection.audioClip");
    CHECK(key(parts[1]) == "playback.refactorEditor.status.selection.camera");

    CHECK(joinParts({"a", "", "b"}) == "a · b");
    CHECK(joinParts({}).empty());
}

void testCountSelection() {
    SelectionModel selection;
    CHECK(countSelection(selection).keyframes == 0);
    selection.setKeyframes({
        {"cam_1", 10},
        {"cam_1", 20}
    });
    auto counts = countSelection(selection);
    CHECK(counts.keyframes == 2 && counts.cuts == 0 && counts.clips == 0);
    selection.select(SelectedClip{"clip_1"});
    counts = countSelection(selection);
    CHECK(counts.clips == 1 && counts.keyframes == 0);
    selection.selectWeatherKeyframes({5, 6, 7});
    CHECK(countSelection(selection).keyframes == 3);
    selection.selectSpeedTrack();
    CHECK(countSelection(selection).tracks == 1);
}

void testExportStatusText() {
    ExportReadiness ready{true, "1080p 60 FPS · H.265 · NVENC", nullptr};
    auto            text = exportStatusText(ExportState::Idle, -1, true, ready);
    CHECK(text.kind == ExportStatusKind::Ready && text.summary == ready.summary && text.opensExportPage);
    CHECK(std::string_view{text.langKey} == "playback.refactorEditor.status.readyWith");

    ExportReadiness blocked{false, "summary", "playback.refactorEditor.export.invalidOutput"};
    text = exportStatusText(ExportState::Idle, -1, true, blocked);
    CHECK(text.kind == ExportStatusKind::Blocked && text.tone == Tone::Dim && text.opensExportPage);
    CHECK(std::string_view{text.langKey} == blocked.issueLangKey);

    text = exportStatusText(ExportState::Idle, -1, false, ready);
    CHECK(text.kind == ExportStatusKind::Unavailable && !text.opensExportPage);

    text = exportStatusText(ExportState::Idle, -1, true, ExportReadiness{});
    CHECK(text.kind == ExportStatusKind::Unavailable);

    text = exportStatusText(ExportState::Running, 42, true, ready);
    CHECK(text.kind == ExportStatusKind::Export && text.percent == 42 && !text.opensExportPage);
    CHECK(text.tone == Tone::Accent);

    text = exportStatusText(ExportState::Completed, 100, true, ready);
    CHECK(text.percent == -1 && text.tone == Tone::Success && text.opensExportPage);
    CHECK(exportStatusText(ExportState::Faulted, -1, true, ready).tone == Tone::Error);

    CHECK(shortReason("请输入有效的输出名称和位置。") == "请输入有效的输出名称和位置");
    CHECK(shortReason("Enter a valid name.") == "Enter a valid name");
    CHECK(shortReason("No stop") == "No stop");
    CHECK(fullLangKey("encoderIssue") == "playback.refactorEditor.export.encoderIssue");
    CHECK(fullLangKey("playback.x") == "playback.x");
}

float codepoints(std::string_view text) {
    float n = 0.0f;
    for (char c : text) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) n += 1.0f;
    }
    return n;
}

void testTruncation() {
    // Everything fits.
    auto fit = fitSegments(100.0f, 2.0f, 20.0f, 30.0f, 40.0f);
    CHECK(fit.left == 20.0f && fit.middle == 30.0f && fit.right == 40.0f);
    // The middle shrinks first.
    fit = fitSegments(80.0f, 2.0f, 20.0f, 30.0f, 40.0f);
    CHECK(fit.left == 20.0f && fit.right == 40.0f && fit.middle == 80.0f - 40.0f - 2.0f - 20.0f - 2.0f);
    // Then it is gone and the left shrinks.
    fit = fitSegments(55.0f, 2.0f, 20.0f, 30.0f, 40.0f);
    CHECK(fit.middle == 0.0f && fit.right == 40.0f && fit.left == 13.0f);
    // Nothing selected: the left keeps its room.
    fit = fitSegments(80.0f, 2.0f, 20.0f, 0.0f, 40.0f);
    CHECK(fit.left == 20.0f && fit.middle == 0.0f);
    // The right segment is never wider than the bar.
    fit = fitSegments(30.0f, 2.0f, 20.0f, 30.0f, 40.0f);
    CHECK(fit.right == 30.0f && fit.left == 0.0f && fit.middle == 0.0f);

    CHECK(elide("abcdef", 10.0f, codepoints) == "abcdef");
    CHECK(elide("abcdef", 4.0f, codepoints) == "abc…");
    CHECK(elide("已选四个关键帧", 3.0f, codepoints) == "已选…");
    CHECK(elide("abc", 0.5f, codepoints).empty());
    CHECK(elide("abc", 1.0f, codepoints) == "…");
}

} // namespace

void runStatusBarTextTests() {
    gFailureCount = 0;
    testSelectionSummary();
    testCountSelection();
    testExportStatusText();
    testTruncation();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " StatusBarText test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
