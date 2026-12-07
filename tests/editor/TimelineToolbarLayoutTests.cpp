#include "playback/editor/ui/panels/TimelineToolbarLayout.h"

#include <cmath>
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

bool approx(float a, float b) { return std::abs(a - b) < 0.001f; }

// Estimated group widths at UI scale 1.5 with English labels.
GroupWidths estimatedWidths() {
    GroupWidths w;
    w.timecode  = 102.0f;
    w.total     = 140.0f;
    w.play      = 322.0f;
    w.inOut     = 86.0f;
    w.history   = 86.0f;
    w.snap      = 40.0f;
    w.separator = 19.0f;
    w.edge      = 9.0f;
    return w;
}

void testWideRowCentersPlayback() {
    GroupWidths const w = estimatedWidths();
    Fit const         f = fit(1500.0f, w);
    CHECK(f.rows == 1);
    CHECK(f.showTotal);
    CHECK(approx(f.playX, (1500.0f - w.play) * 0.5f));
    CHECK(approx(f.rightX, 1500.0f - rightWidth(w)));
    CHECK(!f.leftDivider);
    CHECK(!f.rightDivider);
}

void testMediumRowClampsAndSetsDividers() {
    GroupWidths const w = estimatedWidths();

    // Centering is close enough to crowd the right zone without clamping.
    Fit const crowdedRight = fit(900.0f, w);
    CHECK(crowdedRight.rows == 1);
    CHECK(crowdedRight.showTotal);
    CHECK(approx(crowdedRight.playX, (900.0f - w.play) * 0.5f));
    CHECK(!crowdedRight.leftDivider);
    CHECK(crowdedRight.rightDivider);

    // Narrower still: centering would cross the right separator, so playX clamps leftwards.
    Fit const clampedRight = fit(865.0f, w);
    CHECK(clampedRight.rows == 1);
    CHECK(clampedRight.showTotal);
    CHECK(approx(clampedRight.playX, clampedRight.rightX - w.separator - w.play));
    CHECK(clampedRight.leftDivider);
    CHECK(clampedRight.rightDivider);

    // Asymmetric wide left zone: centering would cross the left separator, so playX clamps rightwards.
    GroupWidths wideLeft  = w;
    wideLeft.timecode     = 200.0f;
    wideLeft.inOut        = 20.0f;
    wideLeft.history      = 20.0f;
    wideLeft.snap         = 20.0f;
    Fit const clampedLeft = fit(840.0f, wideLeft);
    CHECK(clampedLeft.rows == 1);
    CHECK(clampedLeft.showTotal);
    CHECK(approx(clampedLeft.playX, leftWidth(wideLeft, true) + wideLeft.separator));
    CHECK(clampedLeft.leftDivider);
    CHECK(!clampedLeft.rightDivider);
}

void testTotalDropsBeforeWrapping() {
    GroupWidths const w = estimatedWidths();
    Fit const         f = fit(800.0f, w);
    CHECK(f.rows == 1);
    CHECK(!f.showTotal);
    CHECK(f.playX >= leftWidth(w, false) + w.separator - 0.001f);
    CHECK(f.playX <= f.rightX - w.separator - w.play + 0.001f);
}

void testVeryNarrowRowWrapsAndManagesTotal() {
    GroupWidths const w = estimatedWidths();

    // Wraps to 2 rows, keeps play centered on row 0, and restores total duration when row 0 has room.
    Fit const wrappedWithTotal = fit(650.0f, w);
    CHECK(wrappedWithTotal.rows == 2);
    CHECK(wrappedWithTotal.showTotal);
    CHECK(approx(wrappedWithTotal.playX, std::max(leftWidth(w, true) + w.separator, (650.0f - w.play) * 0.5f)));
    CHECK(approx(wrappedWithTotal.rightX, 650.0f - rightWidth(w)));
    CHECK(!wrappedWithTotal.rightDivider);

    // Narrower still: wrapped row 0 no longer fits total duration either.
    Fit const wrappedWithoutTotal = fit(520.0f, w);
    CHECK(wrappedWithoutTotal.rows == 2);
    CHECK(!wrappedWithoutTotal.showTotal);
    CHECK(approx(wrappedWithoutTotal.playX, leftWidth(w, false) + w.separator));
    CHECK(approx(wrappedWithoutTotal.rightX, 520.0f - rightWidth(w)));
    CHECK(wrappedWithoutTotal.leftDivider);
    CHECK(!wrappedWithoutTotal.rightDivider);
}

void testExactFullOneRowBoundary() {
    GroupWidths const w    = estimatedWidths();
    float const       full  = leftWidth(w, true) + w.separator + w.play + w.separator + rightWidth(w);
    Fit const         at    = fit(full, w);
    Fit const         under = fit(full - 1.0f, w);
    CHECK(at.rows == 1);
    CHECK(at.showTotal);
    CHECK(under.rows == 1);
    CHECK(!under.showTotal);
}

} // namespace

void runTimelineToolbarLayoutTests() {
    testWideRowCentersPlayback();
    testMediumRowClampsAndSetsDividers();
    testTotalDropsBeforeWrapping();
    testVeryNarrowRowWrapsAndManagesTotal();
    testExactFullOneRowBoundary();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " TimelineToolbarLayout test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
