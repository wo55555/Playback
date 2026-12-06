#include "playback/core/replay/ReplayReloadState.h"

#include <cstdlib>
#include <iostream>

namespace {

using namespace playback::core::replay;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

void testBlockingScreenWaits() {
    PendingReloadInputs in;
    in.showingBlockingScreen = true;
    in.onStartMenu           = false;
    in.startMenuOnStack      = true;
    in.elapsedMs             = 20000;
    CHECK(evaluatePendingReload(in) == PendingReloadAction::Wait);
}

void testStuckOnPlayScreenPopsToStartMenu() {
    PendingReloadInputs in;
    in.onStartMenu       = false;
    in.startMenuOnStack  = true;
    in.scheduledPopCount = 0;
    in.popRateLimited    = false;
    in.elapsedMs         = 100;
    CHECK(evaluatePendingReload(in) == PendingReloadAction::PopToStartMenu);

    // Rate-limited pop waits
    in.popRateLimited = true;
    CHECK(evaluatePendingReload(in) == PendingReloadAction::Wait);

    // Scheduled pop already pending waits
    in.popRateLimited    = false;
    in.scheduledPopCount = 1;
    CHECK(evaluatePendingReload(in) == PendingReloadAction::Wait);

    // StartMenu not on stack waits
    in.scheduledPopCount = 0;
    in.startMenuOnStack  = false;
    CHECK(evaluatePendingReload(in) == PendingReloadAction::Wait);
}

void testOnStartMenuReadiness() {
    PendingReloadInputs in;
    in.onStartMenu       = true;
    in.startMenuOnStack  = true;
    in.scheduledPopCount = 0;
    in.screenModelReady  = false;
    CHECK(evaluatePendingReload(in) == PendingReloadAction::Wait);

    in.screenModelReady  = true;
    in.scheduledPopCount = 1;
    CHECK(evaluatePendingReload(in) == PendingReloadAction::Wait);

    in.scheduledPopCount = 0;
    CHECK(evaluatePendingReload(in) == PendingReloadAction::StartReplay);

    // popRateLimited only gates PopToStartMenu, not StartReplay when already on StartMenu
    in.popRateLimited = true;
    CHECK(evaluatePendingReload(in) == PendingReloadAction::StartReplay);
}

void testTimeoutAborts() {
    {
        PendingReloadInputs in;
        in.onStartMenu      = false;
        in.startMenuOnStack = true;
        in.elapsedMs        = kPendingReloadTimeoutMs - 1;
        CHECK(evaluatePendingReload(in) == PendingReloadAction::PopToStartMenu);
    }
    {
        PendingReloadInputs in;
        in.onStartMenu      = false;
        in.startMenuOnStack = true;
        in.elapsedMs        = kPendingReloadTimeoutMs;
        CHECK(evaluatePendingReload(in) == PendingReloadAction::AbortTimeout);
    }
    {
        PendingReloadInputs in;
        in.onStartMenu      = true;
        in.screenModelReady = true;
        in.elapsedMs        = kPendingReloadTimeoutMs + 1;
        CHECK(evaluatePendingReload(in) == PendingReloadAction::AbortTimeout);
    }
}

} // namespace

void runReplayReloadStateTests() {
    gFailureCount = 0;
    testBlockingScreenWaits();
    testStuckOnPlayScreenPopsToStartMenu();
    testOnStartMenuReadiness();
    testTimeoutAborts();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " ReplayReloadState test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
