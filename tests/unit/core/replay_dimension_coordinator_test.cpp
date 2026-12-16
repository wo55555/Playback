#include "playback/core/replay/ReplayDimensionCoordinator.h"

#include <chrono>

#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using std::chrono_literals::operator""ms;
using std::chrono_literals::operator""s;
using Ensure = DimensionEnsureOutcome;
using Poll   = DimensionPollOutcome;
using Status = ports::DimensionTeleportStatus;

constexpr ReplayDimensionCoordinator::TimePoint start{10s};

struct Transition {
    testing::fakes::FakePlatformHost       host;
    testing::fakes::ScopedFakePlatformHost scopedHost{host};
    testing::fakes::FakeGameRuntime        runtime;
    ReplayDimensionCoordinator             coordinator{runtime};
    ports::DimensionTransitionSnapshot&    snapshot{runtime.dimensionSnapshot};

    Transition() {
        runtime.autoCompleteTeleport = false;
        snapshot.localDimensionId    = 0;
        snapshot.playerAvailable     = true;
        snapshot.clientAvailable     = true;
    }

    void arrive() {
        ASSERT_EQ(coordinator.ensure(1, {}, false, start), Ensure::Pending);
        runtime.completeTeleport(0, Status::Succeeded);
        snapshot.localDimensionId = 1;
    }
};

TEST(ReplayDimensionCoordinatorTest, CurrentAndNegativeDimensionsSkipDispatch) {
    Transition t;
    EXPECT_EQ(t.coordinator.ensure(0, {}, false, start), Ensure::Ready);
    EXPECT_EQ(t.coordinator.ensure(-1, {}, true, start), Ensure::Ready);
    EXPECT_TRUE(t.runtime.teleportRequests.empty());
    EXPECT_EQ(t.coordinator.poll(start), Poll::Idle);
}

TEST(ReplayDimensionCoordinatorTest, ExplicitRelocationDispatchesWithinCurrentDimension) {
    Transition t;
    EXPECT_EQ(t.coordinator.ensure(0, ports::LivePose{}, true, start), Ensure::Pending);
    ASSERT_EQ(t.runtime.teleportRequests.size(), 1u);
    auto const& request = t.runtime.teleportRequests.front();
    EXPECT_TRUE(request.relocateWithinDimension);
    EXPECT_TRUE(request.targetPose.has_value());
    EXPECT_EQ(request.targetDimensionId, 0);
}

TEST(ReplayDimensionCoordinatorTest, RequiresServerSuccessAndTwoMatchingUpdates) {
    Transition t;
    ASSERT_EQ(t.coordinator.ensure(1, {}, false, start), Ensure::Pending);
    auto const generation       = t.runtime.teleportRequests.at(0).generation;
    t.snapshot.localDimensionId = 1;
    EXPECT_EQ(t.coordinator.poll(start + 1ms), Poll::Pending);
    EXPECT_EQ(t.coordinator.tracker().settledUpdates(), 0);
    t.runtime.completeTeleport(0, Status::Succeeded);
    EXPECT_EQ(t.coordinator.poll(start + 2ms), Poll::Pending);
    EXPECT_EQ(t.coordinator.tracker().settledUpdates(), 1);
    EXPECT_EQ(t.coordinator.lastCompletedGeneration(), 0u);
    EXPECT_EQ(t.coordinator.lastCompletedDimensionId(), -1);
    EXPECT_EQ(t.coordinator.poll(start + 3ms), Poll::Completed);
    EXPECT_EQ(t.coordinator.lastCompletedGeneration(), generation);
    EXPECT_EQ(t.coordinator.lastCompletedDimensionId(), 1);
    EXPECT_EQ(t.coordinator.poll(start + 4ms), Poll::Idle);
    EXPECT_EQ(t.runtime.ackCalls, 0);
}

TEST(ReplayDimensionCoordinatorTest, InterruptedReadinessRestartsSettling) {
    Transition t;
    t.arrive();
    auto const ready     = t.snapshot;
    auto       now       = start;
    auto       interrupt = [&](auto change) {
        EXPECT_EQ(t.coordinator.poll(now += 1ms), Poll::Pending);
        EXPECT_EQ(t.coordinator.tracker().settledUpdates(), 1);
        change(t.snapshot);
        EXPECT_EQ(t.coordinator.poll(now += 1ms), Poll::Pending);
        EXPECT_EQ(t.coordinator.tracker().settledUpdates(), 0);
        t.snapshot = ready;
    };
    interrupt([](auto& s) { s.playerAvailable = false; });
    interrupt([](auto& s) { s.clientAvailable = false; });
    interrupt([](auto& s) { s.localDimensionId = 0; });
    interrupt([](auto& s) { s.waitingForAck = true; });
    EXPECT_EQ(t.coordinator.poll(now + 1ms), Poll::Pending);
    EXPECT_EQ(t.coordinator.poll(now + 2ms), Poll::Completed);
}

TEST(ReplayDimensionCoordinatorTest, LoadingScreenOnlyAddsDiagnostics) {
    Transition t;
    t.arrive();
    t.snapshot.loadingScreenVisible = true;
    EXPECT_EQ(t.coordinator.poll(start + 1ms), Poll::Pending);
    ASSERT_TRUE(!t.host.logs.empty());
    EXPECT_EQ(t.host.logs.back().first, ports::LogLevel::Debug);
    EXPECT_EQ(t.coordinator.poll(start + 2ms), Poll::Completed);
}

TEST(ReplayDimensionCoordinatorTest, AckRetriesAfterOneSecondAndLatchesSuccess) {
    Transition t;
    t.arrive();
    t.snapshot.waitingForAck = true;
    t.runtime.ackResult      = false;
    EXPECT_EQ(t.coordinator.poll(start + 999ms), Poll::Pending);
    EXPECT_EQ(t.runtime.ackCalls, 0);
    EXPECT_EQ(t.coordinator.poll(start + 1s), Poll::Pending);
    EXPECT_EQ(t.runtime.ackCalls, 1);
    EXPECT_EQ(t.coordinator.tracker().settledUpdates(), 0);
    t.runtime.ackResult = true;
    EXPECT_EQ(t.coordinator.poll(start + 1999ms), Poll::Pending);
    EXPECT_EQ(t.runtime.ackCalls, 1);
    EXPECT_EQ(t.coordinator.poll(start + 2s), Poll::Pending);
    EXPECT_EQ(t.runtime.ackCalls, 2);
    EXPECT_EQ(t.coordinator.tracker().settledUpdates(), 1);
    EXPECT_EQ(t.coordinator.poll(start + 3s), Poll::Completed);
    EXPECT_EQ(t.runtime.ackCalls, 2);
}

TEST(ReplayDimensionCoordinatorTest, SameTargetSkipsRepeatedPreparationAndDispatch) {
    Transition t;
    int        calls   = 0;
    auto       prepare = [&] { return ++calls == 1; };
    EXPECT_EQ(t.coordinator.ensure(1, {}, false, start, prepare), Ensure::Pending);
    EXPECT_EQ(t.coordinator.ensure(1, {}, false, start + 1s, prepare), Ensure::Pending);
    EXPECT_EQ(calls, 1);
    ASSERT_EQ(t.runtime.teleportRequests.size(), 1u);
    EXPECT_FALSE(t.runtime.teleportRequests.front().cancellation.isCancelled());
}

TEST(ReplayDimensionCoordinatorTest, ReplacementIgnoresLateAndMismatchedCompletions) {
    Transition t;
    ASSERT_EQ(t.coordinator.ensure(1, {}, false, start), Ensure::Pending);
    ASSERT_EQ(t.coordinator.ensure(2, {}, false, start + 1ms), Ensure::Pending);
    ASSERT_EQ(t.runtime.teleportRequests.size(), 2u);
    auto const& old     = t.runtime.teleportRequests[0];
    auto const& current = t.runtime.teleportRequests[1];
    EXPECT_TRUE(old.cancellation.isCancelled());
    EXPECT_FALSE(current.cancellation.isCancelled());
    EXPECT_TRUE(current.generation > old.generation);
    t.snapshot.localDimensionId = 2;
    t.runtime.completeTeleport(0, Status::Failed);
    t.runtime.teleportCompletions[1]({old.generation, Status::Succeeded});
    EXPECT_EQ(t.coordinator.poll(start + 2ms), Poll::Pending);
    EXPECT_EQ(t.coordinator.tracker().settledUpdates(), 0);
    t.runtime.completeTeleport(1, Status::Succeeded);
    EXPECT_EQ(t.coordinator.poll(start + 3ms), Poll::Pending);
    EXPECT_EQ(t.coordinator.poll(start + 4ms), Poll::Completed);
    EXPECT_EQ(t.coordinator.lastCompletedGeneration(), current.generation);
    EXPECT_EQ(t.coordinator.lastCompletedDimensionId(), 2);
}

TEST(ReplayDimensionCoordinatorTest, PreparationFailurePreventsDispatch) {
    Transition t;
    EXPECT_EQ(t.coordinator.ensure(1, {}, false, start, [] { return false; }), Ensure::Failed);
    EXPECT_TRUE(t.runtime.teleportRequests.empty());
    EXPECT_FALSE(t.coordinator.lastFailureReason().empty());
    EXPECT_EQ(t.coordinator.poll(start), Poll::Idle);
}

TEST(ReplayDimensionCoordinatorTest, SynchronousFailureAndCancellationFailDuringEnsure) {
    for (auto status : {Status::Failed, Status::Cancelled}) {
        Transition t;
        t.runtime.autoCompleteTeleport = true;
        t.runtime.teleportResult       = status;
        EXPECT_EQ(t.coordinator.ensure(1, {}, false, start), Ensure::Failed);
        EXPECT_TRUE(t.runtime.teleportRequests.at(0).cancellation.isCancelled());
        EXPECT_EQ(
            t.coordinator.lastFailureReason(),
            status == Status::Failed ? "Dimension teleport failed" : "Dimension teleport cancelled"
        );
        EXPECT_EQ(t.coordinator.poll(start), Poll::Idle);
    }
}

TEST(ReplayDimensionCoordinatorTest, ServerFailureAndCancellationImmediatelyFail) {
    for (auto status : {Status::Failed, Status::Cancelled}) {
        Transition t;
        ASSERT_EQ(t.coordinator.ensure(1, {}, false, start), Ensure::Pending);
        t.runtime.completeTeleport(0, status);
        EXPECT_EQ(t.coordinator.poll(start), Poll::Failed);
        EXPECT_FALSE(t.coordinator.isPending());
        EXPECT_FALSE(t.coordinator.lastFailureReason().empty());
    }
}

TEST(ReplayDimensionCoordinatorTest, TimeoutCancelsAtThirtySeconds) {
    Transition t;
    ASSERT_EQ(t.coordinator.ensure(1, {}, false, start), Ensure::Pending);
    auto const token = t.runtime.teleportRequests.at(0).cancellation;
    EXPECT_EQ(t.coordinator.poll(start + 29999ms), Poll::Pending);
    EXPECT_FALSE(token.isCancelled());
    EXPECT_EQ(t.coordinator.poll(start + 30s), Poll::Failed);
    EXPECT_TRUE(token.isCancelled());
    EXPECT_EQ(t.coordinator.poll(start + 31s), Poll::Idle);
}

TEST(ReplayDimensionCoordinatorTest, CancelDiscardsLateSuccess) {
    Transition t;
    ASSERT_EQ(t.coordinator.ensure(1, {}, false, start), Ensure::Pending);
    t.coordinator.cancel();
    EXPECT_TRUE(t.runtime.teleportRequests.at(0).cancellation.isCancelled());
    t.runtime.completeTeleport(0, Status::Succeeded);
    EXPECT_EQ(t.coordinator.poll(start + 1s), Poll::Idle);
    EXPECT_EQ(t.coordinator.lastCompletedGeneration(), 0u);
    EXPECT_EQ(t.coordinator.lastCompletedDimensionId(), -1);
}

TEST(ReplayDimensionCoordinatorTest, CompletionCanOutliveCoordinator) {
    testing::fakes::FakeGameRuntime runtime;
    runtime.autoCompleteTeleport = false;
    {
        ReplayDimensionCoordinator coordinator{runtime};
        ASSERT_EQ(coordinator.ensure(1, {}, false, start), Ensure::Pending);
    }
    EXPECT_TRUE(runtime.teleportRequests.at(0).cancellation.isCancelled());
    runtime.completeTeleport(0, Status::Succeeded);
    EXPECT_EQ(runtime.ackCalls, 0);
    EXPECT_EQ(runtime.teleportRequests.size(), 1u);
}

} // namespace
} // namespace playback::core::replay
