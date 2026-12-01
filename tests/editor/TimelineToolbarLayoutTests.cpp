#include "playback/editor/ui/panels/TimelineToolbarLayout.h"

#include <cstdlib>
#include <iostream>

namespace {

using namespace playback::editor::ui::timeline_toolbar;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

// Estimated group widths at UI scale 1.5 with English labels.
GroupWidths estimatedWidths() {
    GroupWidths w;
    w.timecode     = 102.0f;
    w.total        = 140.0f;
    w.play         = 322.0f;
    w.inOut        = 86.0f;
    w.history      = 86.0f;
    w.editLabelled = 489.0f;
    w.editIcons    = 174.0f;
    w.utility      = 123.0f;
    w.separator    = 19.0f;
    w.edge         = 9.0f;
    return w;
}

void testWideRowKeepsEverything() {
    Fit const f = fit(1500.0f, estimatedWidths());
    CHECK(f.rows == 1);
    CHECK(f.editLabels);
    CHECK(f.showTotal);
}

void testDefaultInGameWidthDropsLabelsFirst() {
    Fit const f = fit(1248.0f, estimatedWidths());
    CHECK(f.rows == 1);
    CHECK(!f.editLabels);
    CHECK(f.showTotal);
}

void testTotalGoesBeforeWrapping() {
    Fit const f = fit(1000.0f, estimatedWidths());
    CHECK(f.rows == 1);
    CHECK(!f.editLabels);
    CHECK(!f.showTotal);
}

void testMinimumWidthWrapsAndRestoresText() {
    Fit const f = fit(800.0f, estimatedWidths());
    CHECK(f.rows == 2);
    CHECK(f.editLabels);
    CHECK(f.showTotal);
}

void testWrappedRowsDropTextThatStillDoesNotFit() {
    Fit const f = fit(600.0f, estimatedWidths());
    CHECK(f.rows == 2);
    CHECK(!f.editLabels);
    CHECK(!f.showTotal);
}

void testExactFitStaysOnOneRow() {
    GroupWidths const w    = estimatedWidths();
    float const       full = leftWidth(w, true) + w.separator + rightWidth(w, true);
    CHECK(fit(full, w).rows == 1);
    CHECK(fit(full, w).editLabels);
    CHECK(!fit(full - 1.0f, w).editLabels);
}

} // namespace

void runTimelineToolbarLayoutTests() {
    testWideRowKeepsEverything();
    testDefaultInGameWidthDropsLabelsFirst();
    testTotalGoesBeforeWrapping();
    testMinimumWidthWrapsAndRestoresText();
    testWrappedRowsDropTextThatStillDoesNotFit();
    testExactFitStaysOnOneRow();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " TimelineToolbarLayout test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
