#include "playback/game/System.h"

#include <memory>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::game {
namespace {

TEST(SystemBoundaryTest, ContextsStartIsolatedWithNoAvailableCapabilities) {
    fake::ScopedFakeContext first, second;
    ASSERT_NE(first.ctx.get(), nullptr);
    ASSERT_NE(second.ctx.get(), nullptr);
    EXPECT_NE(first.ctx.get(), second.ctx.get());
    fake::setAllCapabilitiesAvailable(first, true);
    EXPECT_TRUE(client::capabilitySnapshot(first).clientTick.available);
    const auto caps = client::capabilitySnapshot(second);
    EXPECT_FALSE(caps.clientTick.available);
    EXPECT_FALSE(caps.worldLaunch.available);
    EXPECT_FALSE(caps.dimensionChange.available);
    EXPECT_FALSE(caps.chunkInjection.available);
    EXPECT_FALSE(caps.persistentChunks.available);
    EXPECT_FALSE(caps.worldSnapshot.available);
    EXPECT_FALSE(caps.observerPose.available);
    EXPECT_FALSE(caps.cameraRoll.available);
    EXPECT_FALSE(caps.hideParticles.available);
    EXPECT_FALSE(caps.solidSky.available);
    EXPECT_FALSE(caps.seekFreeze.available);
    EXPECT_FALSE(caps.subjectHidden.available);
    EXPECT_FALSE(caps.entityInterpolation.available);
    EXPECT_FALSE(caps.observerSkinHud.available);
    EXPECT_FALSE(caps.firstPersonHands.available);
    EXPECT_FALSE(caps.resourcePacks.available);
    EXPECT_FALSE(caps.fmodCapture.available);
    EXPECT_FALSE(caps.exportClock.available);
    EXPECT_FALSE(caps.screenPreview.available);
    EXPECT_FALSE(caps.blockRaycast.available);
    EXPECT_TRUE(system::isSettled(second));
}

TEST(SystemBoundaryTest, ReportsConfiguredPathsClocksAndHostProperties) {
    fake::ScopedFakeContext ctx;
    fake::setStoragePaths(ctx, {"root", "recordings", "cache", "settings"});
    fake::setSteadyNowNs(ctx, 5000000001LL);
    fake::setWallNowMs(ctx, 1234567890123LL);
    fake::setGameVersion(ctx, "1.2.3");
    fake::setPlatformName(ctx, "mobile");
    fake::setLocale(ctx, "zh_CN");
    fake::setTouchPrimary(ctx, true);
    const auto paths = std::get<StoragePaths>(system::storagePaths(ctx));
    EXPECT_EQ(paths.root, "root");
    EXPECT_EQ(paths.replays, "recordings");
    EXPECT_EQ(paths.cache, "cache");
    EXPECT_EQ(paths.config, "settings");
    EXPECT_EQ(system::steadyNowNs(ctx), 5000000001LL);
    EXPECT_EQ(system::wallNowMs(ctx), 1234567890123LL);
    EXPECT_EQ(system::gameVersion(ctx), "1.2.3");
    EXPECT_EQ(system::platformName(ctx), "mobile");
    EXPECT_EQ(system::activeLocale(ctx), "zh_CN");
    EXPECT_TRUE(system::isTouchPrimary(ctx));
    system::log(ctx, LogLevel::Info, "ready");
    const auto messages = fake::logMessages(ctx);
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_EQ(messages.front(), "ready");
}

TEST(SystemBoundaryTest, MountAndUnmountRefreshCapabilitiesEvenOnPartialFailure) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const std::vector<ResourcePackEntry> packs{
        {"a", "1", "base",  0},
        {"b", "2", "extra", 1}
    };
    auto       revision = client::capabilitySnapshot(ctx).revision;
    const auto full     = std::get<ResourcePackMountReport>(system::mountResourcePacks(ctx, packs));
    EXPECT_TRUE(full.allMounted);
    EXPECT_TRUE(full.failures.empty());
    ASSERT_EQ(full.mountedIds.size(), 2u);
    EXPECT_EQ(full.mountedIds[0], "a");
    EXPECT_EQ(full.mountedIds[1], "b");
    EXPECT_EQ(std::get<0>(system::activeResourcePacks(ctx)).size(), 2u);
    EXPECT_GT(client::capabilitySnapshot(ctx).revision, revision);
    revision = client::capabilitySnapshot(ctx).revision;
    EXPECT_TRUE(isOk(system::unmountResourcePacks(ctx)));
    EXPECT_TRUE(std::get<0>(system::activeResourcePacks(ctx)).empty());
    EXPECT_GT(client::capabilitySnapshot(ctx).revision, revision);

    fake::setMountFailures(ctx, {makeError(ErrorCode::Failed, "1", "mount", "missing b")});
    revision           = client::capabilitySnapshot(ctx).revision;
    const auto partial = std::get<ResourcePackMountReport>(system::mountResourcePacks(ctx, packs));
    EXPECT_FALSE(partial.allMounted);
    ASSERT_EQ(partial.failures.size(), 1u);
    EXPECT_EQ(partial.failures.front().code, ErrorCode::Failed);
    EXPECT_EQ(partial.failures.front().reason, "missing b");
    EXPECT_GT(client::capabilitySnapshot(ctx).revision, revision);
    EXPECT_EQ(std::get<Error>(world::launchReplayWorld(ctx, {"test", "id"})).code, ErrorCode::Rejected);
    EXPECT_TRUE(isOk(system::unmountResourcePacks(ctx)));
    EXPECT_TRUE(isOk(world::launchReplayWorld(ctx, {"test", "id"})));
}

TEST(SystemBoundaryTest, ExecutesCurrentTasksAndCancelsExpiredGuards) {
    int                      runs = 0;
    std::vector<TaskOutcome> outcomes;
    fake::ScopedFakeContext  ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto guard = fake::advanceWorldGuard(ctx, 1);
    auto       post  = [&] {
        return system::postToGameThread(ctx, guard, [&] { ++runs; }, [&](TaskOutcome o) { outcomes.push_back(o); });
    };
    ASSERT_TRUE(isOk(post()));
    ASSERT_TRUE(fake::runNextTask(ctx));
    EXPECT_EQ(runs, 1);
    ASSERT_TRUE(isOk(post()));
    fake::advanceWorldGuard(ctx, 1);
    ASSERT_TRUE(fake::runNextTask(ctx));
    EXPECT_EQ(runs, 1);
    ASSERT_EQ(outcomes.size(), 2u);
    EXPECT_EQ(outcomes[0], TaskOutcome::Executed);
    EXPECT_EQ(outcomes[1], TaskOutcome::Cancelled);
    EXPECT_TRUE(system::isSettled(ctx));
}

TEST(SystemBoundaryTest, EvictionAndShutdownCountTasksUntilCompletionReturns) {
    int                      runs = 0;
    std::vector<TaskOutcome> outcomes;
    std::vector<std::size_t> counts;
    std::vector<int>         completed;
    fake::ScopedFakeContext  ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    fake::setMaxPendingTasks(ctx, 1);
    const auto guard = fake::advanceWorldGuard(ctx, 0);
    auto       run   = [&] { ++runs; };
    auto       done  = [&](int id) {
        return [&, id](TaskOutcome outcome) {
            completed.push_back(id);
            outcomes.push_back(outcome);
            counts.push_back(system::pendingTaskCount(ctx));
        };
    };
    ASSERT_TRUE(isOk(system::postToGameThread(ctx, guard, run, done(1))));
    ASSERT_TRUE(isOk(system::postToGameThread(ctx, guard, run, done(2))));
    ASSERT_EQ(outcomes.size(), 1u);
    EXPECT_EQ(completed.front(), 1);
    EXPECT_EQ(outcomes.front(), TaskOutcome::Evicted);
    EXPECT_EQ(counts.front(), 2u);
    EXPECT_EQ(system::pendingTaskCount(ctx), 1u);
    EXPECT_FALSE(system::isSettled(ctx));
    EXPECT_TRUE(isOk(system::drainTasks(ctx)));
    EXPECT_TRUE(isOk(system::drainTasks(ctx)));
    EXPECT_FALSE(fake::runNextTask(ctx));
    ASSERT_EQ(outcomes.size(), 2u);
    EXPECT_EQ(completed.back(), 2);
    EXPECT_EQ(outcomes.back(), TaskOutcome::Shutdown);
    EXPECT_EQ(counts.back(), 1u);
    EXPECT_EQ(runs, 0);
    EXPECT_EQ(system::pendingTaskCount(ctx), 0u);
    EXPECT_TRUE(system::isSettled(ctx));
}

TEST(SystemBoundaryTest, SynchronousRejectionReleasesBothCallbacks) {
    auto                    calls = std::make_shared<int>(0);
    fake::ScopedFakeContext ctx;
    const auto              guard = fake::advanceWorldGuard(ctx, 0);
    const auto result = system::postToGameThread(ctx, guard, [calls] { ++*calls; }, [calls](TaskOutcome) { ++*calls; });
    EXPECT_EQ(std::get<Error>(result).code, ErrorCode::Unavailable);
    EXPECT_EQ(calls.use_count(), 1L);
    EXPECT_EQ(system::pendingTaskCount(ctx), 0u);
    EXPECT_FALSE(fake::runNextTask(ctx));
    EXPECT_TRUE(isOk(system::drainTasks(ctx)));
    EXPECT_EQ(*calls, 0);
}

} // namespace
} // namespace playback::game
