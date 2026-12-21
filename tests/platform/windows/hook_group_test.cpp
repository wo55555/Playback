#include "playback/platform/windows/game/HookGroup.h"
#include "testing/test_framework.h"

#include <chrono>
#include <latch>
#include <string>
#include <thread>
#include <utility>

namespace playback::game {
namespace {

using std::chrono::milliseconds;

TEST(HookGroupTest, RollsBackInReverseOrderOnFailure) {
    static thread_local std::string calls;
    calls.clear();
    HookGroup group{
        {"first", [] { calls += 'A'; return true; }, [] { calls += 'a'; return true; }},
        {"second", [] { calls += 'B'; return true; }, [] { calls += 'b'; return true; }},
        {"failed", [] { calls += 'C'; return false; }, nullptr},
        {"skipped", [] { calls += 'D'; return true; }, nullptr},
    };
    EXPECT_FALSE(group.install("test"));
    EXPECT_EQ(calls, "ABCba");
    EXPECT_FALSE(group.anyInstalled());
    EXPECT_FALSE(group.tryEnter());
}

TEST(HookGroupTest, InstallAllContinuesAndRemovesOnlySuccessfulSlots) {
    static thread_local std::string removed;
    removed.clear();
    HookGroup group{
        {"first", [] { return true; }, [] { removed += 'A'; return true; }},
        {"failed", [] { return false; }, [] { removed += 'B'; return true; }},
        {"last", [] { return true; }, [] { removed += 'C'; return true; }},
    };
    EXPECT_FALSE(group.installAll("test"));
    EXPECT_TRUE(group.anyInstalled());
    EXPECT_FALSE(group.allInstalled());
    EXPECT_TRUE(group.uninstall());
    EXPECT_EQ(removed, "CA");
    EXPECT_FALSE(group.anyInstalled());
}

TEST(HookGroupTest, RejectsNewCallsDuringRemovalAndDrainsExistingLease) {
    static std::latch* removing;
    std::latch started{1};
    removing = &started;
    HookGroup group{{"slot", [] { return true; }, [] { removing->count_down(); return true; }}};
    ASSERT_TRUE(group.install("test"));
    bool drained = false;
    std::thread worker;
    {
        auto lease = group.tryEnter();
        ASSERT_TRUE(lease);
        worker = std::thread([&] { drained = group.uninstall(); });
        started.wait();
        EXPECT_FALSE(group.tryEnter());
        EXPECT_FALSE(group.waitForActiveCalls(milliseconds{0}));
    }
    worker.join();
    EXPECT_TRUE(drained);
    EXPECT_TRUE(group.waitForActiveCalls(milliseconds{0}));
    removing = nullptr;
}

TEST(HookGroupTest, HeldLeaseTimesOutUntilReleasedAndReinstallReopensAdmission) {
    HookGroup group{{"slot", [] { return true; }, [] { return true; }}};
    ASSERT_TRUE(group.install("test"));
    {
        auto lease = group.tryEnter();
        ASSERT_TRUE(lease);
        EXPECT_FALSE(group.uninstall(milliseconds{1}));
        EXPECT_FALSE(group.install("test"));
        EXPECT_FALSE(group.installAll("test"));
        EXPECT_FALSE(group.tryEnter());
        EXPECT_FALSE(group.anyInstalled());
    }
    EXPECT_FALSE(group.install("test"));
    EXPECT_FALSE(group.tryEnter());
    ASSERT_TRUE(group.uninstall(milliseconds{0}));
    ASSERT_TRUE(group.installAll("test"));
    EXPECT_TRUE(group.tryEnter());
    EXPECT_TRUE(group.uninstall());
}

TEST(HookGroupTest, FailedUnhookRequiresSuccessfulCleanupBeforeReinstall) {
    static thread_local bool canRemove;
    canRemove = false;
    HookGroup group{{"slot", [] { return true; }, [] { return canRemove; }}};
    ASSERT_TRUE(group.install("test"));
    EXPECT_FALSE(group.uninstall());
    EXPECT_TRUE(group.anyInstalled());
    EXPECT_FALSE(group.install("test"));
    EXPECT_FALSE(group.installAll("test"));
    EXPECT_FALSE(group.tryEnter());
    canRemove = true;
    ASSERT_TRUE(group.uninstall());
    ASSERT_TRUE(group.install("test"));
    EXPECT_TRUE(group.tryEnter());
    EXPECT_TRUE(group.uninstall());
}

TEST(HookGroupTest, MovedGroupAllowsStateQueriesInsideCallbacks) {
    static thread_local HookGroup* current;
    HookGroup original;
    original.add({"slot", [] { return !current->anyInstalled() && !current->allInstalled(); },
                          [] { return current->anyInstalled() && current->allInstalled(); }});
    HookGroup group(std::move(original));
    current = &group;
    EXPECT_TRUE(group.install("test"));
    EXPECT_TRUE(group.allInstalled());
    EXPECT_TRUE(group.uninstall());
    EXPECT_FALSE(group.anyInstalled());
    current = nullptr;
}

} // namespace
} // namespace playback::game
