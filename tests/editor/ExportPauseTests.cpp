#include "playback/exporting/ExportPauseClock.h"
#include "playback/exporting/ExportTypes.h"

#include <chrono>
#include <cstdlib>
#include <iostream>

namespace {

using namespace playback::exporting;
using namespace std::chrono_literals;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

void testPauseStateTransitions() {
    using S = ExportState;
    CHECK(canPauseExport(S::Running));
    for (auto state :
         {S::Idle, S::Preparing, S::Paused, S::Finalizing, S::Cancelling, S::Completed, S::Cancelled, S::Faulted}) {
        CHECK(!canPauseExport(state));
    }
    CHECK(canResumeExport(S::Paused));
    for (auto state :
         {S::Idle, S::Preparing, S::Running, S::Finalizing, S::Cancelling, S::Completed, S::Cancelled, S::Faulted}) {
        CHECK(!canResumeExport(state));
    }
    // A paused export keeps the editor locked and stays cancellable.
    CHECK(isExportActive(S::Paused));
    CHECK(isExportActive(S::Running));
    CHECK(isExportActive(S::Cancelling));
    CHECK(!isExportActive(S::Completed));
    CHECK(!isExportActive(S::Cancelled));
    CHECK(!isExportActive(S::Faulted));
    CHECK(!isExportActive(S::Idle));
}

void testPauseClockExcludesPausedTime() {
    ExportPauseClock::TimePoint const t0{};
    ExportPauseClock                  clock{t0};
    CHECK(clock.activeElapsed(t0 + 10s) == 10s);

    clock.setPaused(true, t0 + 10s);
    CHECK(clock.isPaused());
    CHECK(clock.activeElapsed(t0 + 25s) == 10s);
    // Mirroring the same state every frame must not move the pause start.
    clock.setPaused(true, t0 + 30s);
    CHECK(clock.activeElapsed(t0 + 40s) == 10s);

    clock.setPaused(false, t0 + 40s);
    CHECK(!clock.isPaused());
    CHECK(clock.activeElapsed(t0 + 45s) == 15s);
    clock.setPaused(false, t0 + 50s);
    CHECK(clock.activeElapsed(t0 + 50s) == 20s);

    clock.setPaused(true, t0 + 50s);
    clock.setPaused(false, t0 + 80s);
    CHECK(clock.activeElapsed(t0 + 90s) == 30s);

    clock.reset(t0 + 100s);
    CHECK(!clock.isPaused());
    CHECK(clock.activeElapsed(t0 + 105s) == 5s);
}

void testPausedSpeedAndEstimate() {
    // 300 frames in 10 unpaused seconds, with a 60 s pause in the middle, is still 30 frames/s.
    ExportPauseClock::TimePoint const t0{};
    ExportPauseClock                  clock{t0};
    auto const                        firstFrameActive = clock.activeElapsed(t0 + 2s);
    clock.setPaused(true, t0 + 7s);
    clock.setPaused(false, t0 + 67s);
    auto const   span   = std::chrono::duration<double>(clock.activeElapsed(t0 + 72s) - firstFrameActive).count();
    double const speed  = 300.0 / span;
    double const remain = 600.0 / speed;
    CHECK(span == 10.0);
    CHECK(speed == 30.0);
    CHECK(remain == 20.0);
}

void testPauseClockNeverNegative() {
    ExportPauseClock::TimePoint const t0{};
    ExportPauseClock                  clock{t0 + 10s};
    CHECK(clock.activeElapsed(t0) == ExportPauseClock::Duration::zero());
    clock.setPaused(true, t0 + 20s);
    clock.setPaused(false, t0 + 15s);
    CHECK(clock.activeElapsed(t0 + 20s) == 10s);
}

} // namespace

void runExportPauseTests() {
    gFailureCount = 0;
    testPauseStateTransitions();
    testPauseClockExcludesPausedTime();
    testPausedSpeedAndEstimate();
    testPauseClockNeverNegative();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " ExportPause test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
