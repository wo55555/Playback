#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketLifecycle.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ChunkInjectionQueue.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/WorldDriver.h"
#include "playback/core/replay/WorldSync.h"
#include "playback/io/ZipArchive.h"
#include "testing/replay_tick_driver.h"
#include "testing/scoped_temp_dir.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

namespace fake = game::fake;
namespace ids  = protocol::PacketIds;
using Launch   = game::NativeProgress;
using Phase    = WorldSync::Phase;
using Ensure   = WorldSync::DimensionEnsureOutcome;
using Poll     = WorldSync::DimensionPollOutcome;
using Packs    = ServerResourcePackStatus;
using Ticket   = PacketStreamer::PacketTicketState;

constexpr std::string_view kReplayId      = "__playback_replay_world__00000000-0000-4000-8000-000000000001";
constexpr std::string_view kOtherReplayId = "__playback_replay_world__00000000-0000-4000-8000-000000000002";

TEST(WorldSyncLifecycleTest, ReplayLaunchCancelLateCompletion) {
    using Decision = ReplayLifecycleDecision;
    ReplaySessionFacts facts{.leaveDone = true};
    EXPECT_EQ(decideReplayLaunch(facts, kReplayId, 2), Decision::Allow);
    EXPECT_EQ(decideReplayLaunch(facts, "foreign", 0), Decision::Invalid);
    EXPECT_EQ(decideReplayLaunch(facts, kReplayId, -1), Decision::Invalid);
    EXPECT_EQ(decideReplayLaunch(facts, kReplayId, 3), Decision::Invalid);
    EXPECT_EQ(decideReplayLaunch({}, kReplayId, 0), Decision::Busy);
    EXPECT_EQ(decideReplayLaunch({.inWorld = true, .leaveDone = true}, kReplayId, 0), Decision::Busy);
    EXPECT_EQ(decideReplayLaunch({.inServer = true, .leaveDone = true}, kReplayId, 0), Decision::Busy);
    EXPECT_EQ(decideReplayLaunch({.localServerBusy = true, .leaveDone = true}, kReplayId, 0), Decision::Busy);

    facts.launchId      = kReplayId;
    facts.launchPending = true;
    EXPECT_EQ(decideReplayLaunch(facts, kOtherReplayId, 0), Decision::Busy);
    EXPECT_EQ(decideReplayCancel(facts, ""), Decision::Invalid);
    EXPECT_EQ(decideReplayCancel(facts, "foreign"), Decision::Invalid);
    EXPECT_EQ(decideReplayCancel(facts, kOtherReplayId), Decision::Ignore);
    EXPECT_FALSE(acceptReplayLaunchCompletion(facts, kOtherReplayId, false));
    EXPECT_TRUE(acceptReplayLaunchCompletion(facts, kReplayId, false));
    EXPECT_EQ(decideReplayCancel(facts, kReplayId), Decision::Allow);

    facts.launchPending = false;
    EXPECT_EQ(decideReplayCancel(facts, kReplayId), Decision::Ignore);
    EXPECT_FALSE(acceptReplayLaunchCompletion(facts, kReplayId, false));
    // A callback from the cancelled attempt can arrive during a retry of the same ID.
    facts.launchPending = true;
    EXPECT_FALSE(acceptReplayLaunchCompletion(facts, kReplayId, true));
}

TEST(WorldSyncLifecycleTest, ReplayLeaveDeleteGuards) {
    using Decision = ReplayLifecycleDecision;
    ReplaySessionFacts facts{.activeId = "foreign", .launchId = kReplayId};
    EXPECT_EQ(decideReplayLeave(facts), Decision::Invalid);
    facts.activeId = kOtherReplayId;
    EXPECT_EQ(decideReplayLeave(facts), Decision::Invalid);
    facts.cancelledId = kOtherReplayId;
    EXPECT_EQ(decideReplayLeave(facts), Decision::Allow);
    facts.activeId = kReplayId;
    EXPECT_EQ(decideReplayLeave(facts), Decision::Allow);

    facts.leaveDone = true;
    EXPECT_EQ(decideReplayDelete(facts, "foreign"), Decision::Invalid);
    EXPECT_EQ(decideReplayDelete(facts, ".."), Decision::Invalid);
    EXPECT_EQ(decideReplayDelete(facts, std::string(kReplayId) + "/../other"), Decision::Invalid);
    EXPECT_EQ(decideReplayDelete(facts, kReplayId), Decision::Busy);
    EXPECT_EQ(decideReplayDelete({.inWorld = true, .leaveDone = true}, kReplayId), Decision::Busy);
    EXPECT_EQ(decideReplayDelete({.inServer = true, .leaveDone = true}, kReplayId), Decision::Busy);
    EXPECT_EQ(decideReplayDelete({.localServerBusy = true, .leaveDone = true}, kReplayId), Decision::Busy);
    facts.activeId  = {};
    facts.leaveDone = false;
    EXPECT_EQ(decideReplayDelete(facts, kReplayId), Decision::Busy);
    facts.leaveDone     = true;
    facts.launchPending = true;
    EXPECT_EQ(decideReplayDelete(facts, kReplayId), Decision::Busy);
    EXPECT_EQ(decideReplayDelete(facts, kOtherReplayId), Decision::Allow);
    facts.launchPending = false;
    EXPECT_EQ(decideReplayDelete(facts, kReplayId), Decision::Allow);
}

TEST(WorldSyncLifecycleTest, ReplayDimensionAckMatrix) {
    using Decision = ReplayLifecycleDecision;
    using Progress = game::NativeProgress;
    ReplayDimensionFacts facts{
        .targetSession = replayInitialTargetSession(7, 1, 1),
        .liveSession   = 7,
        .targetId      = 1,
        .liveId        = 1,
        .worldReady    = true
    };
    EXPECT_EQ(facts.targetSession, 7u);
    for (auto progress : {Progress::Idle, Progress::Pending, Progress::Ready, Progress::Failed}) {
        facts.progress = progress;
        EXPECT_EQ(pollReplayDimension(facts), progress == Progress::Pending ? Progress::Ready : progress);
        for (bool waiting : {false, true}) {
            facts.waitingForAck = waiting;
            bool const allow    = waiting && (progress == Progress::Pending || progress == Progress::Ready);
            EXPECT_EQ(decideReplayDimensionAck(facts), allow ? Decision::Allow : Decision::Stale);
        }
    }

    facts.progress      = Progress::Pending;
    facts.waitingForAck = true;
    facts.worldReady    = false;
    EXPECT_EQ(pollReplayDimension(facts), Progress::Pending);
    EXPECT_EQ(decideReplayDimensionAck(facts), Decision::Allow);
    facts.worldReady = true;
    facts.liveId     = 0;
    EXPECT_EQ(pollReplayDimension(facts), Progress::Pending);
    EXPECT_EQ(decideReplayDimensionAck(facts), Decision::Stale);
    facts.liveId      = 1;
    facts.liveSession = 8;
    EXPECT_EQ(pollReplayDimension(facts), Progress::Failed);
    EXPECT_EQ(decideReplayDimensionAck(facts), Decision::Stale);
    facts.progress = Progress::Ready;
    EXPECT_EQ(pollReplayDimension(facts), Progress::Ready);
    EXPECT_EQ(decideReplayDimensionAck(facts), Decision::Stale);
    facts.progress      = Progress::Pending;
    facts.targetSession = replayInitialTargetSession(7, 0, 1);
    EXPECT_EQ(facts.targetSession, 0u);
    EXPECT_EQ(pollReplayDimension(facts), Progress::Pending);
    facts.liveSession = 0;
    EXPECT_EQ(pollReplayDimension(facts), Progress::Pending);
    EXPECT_EQ(decideReplayDimensionAck(facts), Decision::Stale);

    auto const nan = std::numeric_limits<float>::quiet_NaN();
    auto const inf = std::numeric_limits<float>::infinity();
    EXPECT_TRUE(validReplayTeleport(0, -1, 64, 0));
    EXPECT_FALSE(validReplayTeleport(-1, 0, 64, 0));
    EXPECT_FALSE(validReplayTeleport(1, nan, 64, 0));
    EXPECT_FALSE(validReplayTeleport(1, 0, inf, 0));
    EXPECT_FALSE(validReplayTeleport(1, 0, 64, -inf));
}

struct WorldSyncTest : ::testing::Test {
    fake::ScopedFakeContext ctx;
    WorldSync               sync{*ctx};
    game::SessionState      session;

    void SetUp() override {
        fake::setAllCapabilitiesAvailable(ctx, true);
        game::StoragePaths paths;
        paths.worldsRoot = "worlds";
        fake::setStoragePaths(ctx, paths);
        session                 = game::client::sessionState(ctx);
        session.clientAvailable = true;
        session.leaveDone       = true;
        fake::setSessionState(ctx, session);
        at(0);
    }

    void at(int ms) { sync.setNowForTest(WorldSync::TimePoint{} + std::chrono::milliseconds(ms)); }

    void expectIsolation(bool active, bool joined, bool suppress) {
        auto const state = fake::replayState(ctx).simulation;
        EXPECT_EQ(state.isolated, active);
        EXPECT_EQ(state.joined, joined);
        EXPECT_EQ(state.suppressServerSubTick, suppress);
    }

    void ready() {
        auto const request = fake::replayState(ctx).launchRequest;
        ASSERT_TRUE(request);
        ++session.guard.sessionId;
        session.inWorld         = true;
        session.leaveDone       = false;
        session.worldReady      = true;
        session.networkReady    = true;
        session.playerAvailable = true;
        session.gameType        = 6;
        session.levelId         = request->levelId;
        session.worldName       = request->worldName;
        fake::setSessionState(ctx, session);
        fake::setLaunchWorldStatus(ctx, {Launch::Ready, session.levelId, {}});
    }

    void joinWithReportedName(std::string const& archived, std::string const& reported) {
        ReplayWorldSpec spec{};
        spec.levelName = archived;
        ASSERT_TRUE(sync.enterReplayWorld(spec));
        ready();
        ASSERT_FALSE(session.levelId.empty());
        // The native display name can differ from the archive even for the same launch ID.
        session.worldName = reported;
        fake::setSessionState(ctx, session);
        EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
        ASSERT_TRUE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
        EXPECT_EQ(sync.activeGuard(), session.guard);
        EXPECT_TRUE(sync.worldState().ready);
        expectIsolation(true, true, true);
    }

    void join() {
        ASSERT_TRUE(sync.enterReplayWorld({}));
        ready();
        EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
        ASSERT_TRUE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
    }

    void joinAndLeaveToIdle() {
        join();
        sync.leaveReplayWorld();
        ASSERT_EQ(sync.phase(), Phase::Leaving);
        for (int i = 0; i < 5 && sync.phase() != Phase::Idle; ++i) sync.tickWorldLifecycle(0.25f);
        ASSERT_EQ(sync.phase(), Phase::Idle);
        session = game::client::sessionState(ctx);
    }

    void showPlayScreen() {
        session.screenName       = "play_screen";
        session.screenOpen       = true;
        session.startMenuOnStack = true;
        session.onStartMenu      = false;
        fake::setSessionState(ctx, session);
    }

    auto popAttempts() { return std::ranges::count(fake::traceSnapshot(ctx), "popTopScreenIfExpected"); }

    void arrive(bool waitingForAck) {
        session.guard.dimensionId = 1;
        fake::setSessionState(ctx, session);
        fake::setDimensionChangeStatus(ctx, {Launch::Ready, session.guard.sessionId, 1, waitingForAck, {}});
    }
};

TEST_F(WorldSyncTest, MatchingLevelIdAcceptsFilteredUtf8Name) {
    joinWithReportedName("Map我的世界", "Map");
}

TEST_F(WorldSyncTest, MatchingLevelIdAcceptsTruncatedName) {
    joinWithReportedName("12345678901234567890123", "1234567890123456789012");
}

TEST_F(WorldSyncTest, MatchingLevelIdAcceptsFallbackName) {
    joinWithReportedName("我的世界", "Playback Replay");
}

TEST_F(WorldSyncTest, MatchingLevelIdAcceptsIntactUtf8Name) {
    joinWithReportedName("我的世界", "我的世界");
}

TEST_F(WorldSyncTest, JoinsOnlyAfterMatchingReadySessionSettlesAndDefersBlockedCleanup) {
    ASSERT_TRUE(sync.enterReplayWorld({}));
    EXPECT_EQ(std::get<0>(game::world::launchStatus(ctx)).progress, Launch::Pending);
    EXPECT_EQ(sync.phase(), Phase::Launching);
    EXPECT_TRUE(sync.worldState().transitioning);
    EXPECT_FALSE(sync.enterReplayWorld({}));
    expectIsolation(true, false, false);
    EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);

    ready();
    EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
    ASSERT_TRUE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
    EXPECT_EQ(sync.phase(), Phase::Active);
    EXPECT_EQ(sync.activeGuard(), session.guard);
    EXPECT_TRUE(sync.worldState().joined);
    EXPECT_TRUE(sync.worldState().ready);
    expectIsolation(true, true, true);

    sync.leaveReplayWorld();
    EXPECT_EQ(sync.phase(), Phase::Leaving);
    expectIsolation(false, false, false);
    sync.tickWorldLifecycle(0.25f);
    ASSERT_EQ(sync.phase(), Phase::CleaningUp);
    auto const deleted = fake::replayState(ctx).deletedLevels;
    ASSERT_EQ(deleted.size(), 1u);
    EXPECT_EQ(deleted.front(), session.levelId);

    // Block direct directory removal after the fake accepts deletion. Stop before the idle sweep.
    auto outside      = game::client::sessionState(ctx);
    outside.leaveDone = false;
    fake::setSessionState(ctx, outside);
    for (int i = 0; i < 120; ++i) ASSERT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_EQ(sync.phase(), Phase::CleaningUp);
    EXPECT_TRUE(sync.worldState().active);
    outside.leaveDone = true;
    fake::setSessionState(ctx, outside);
    for (int i = 0; i < 3; ++i) EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_TRUE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_EQ(sync.phase(), Phase::Idle);
    EXPECT_FALSE(sync.worldState().active);
}

TEST_F(WorldSyncTest, EnteringUnrelatedWorldImmediatelyCancelsLaunchAndReleasesIsolation) {
    ASSERT_TRUE(sync.enterReplayWorld({}));
    auto const id = fake::replayState(ctx).launchRequest->levelId;
    ++session.guard.sessionId;
    session.inWorld   = true;
    session.leaveDone = false;
    session.levelId   = "other";
    fake::setSessionState(ctx, session);

    auto const outcome = sync.tickWorldLifecycle(0.25f);
    EXPECT_TRUE(outcome.launchFailed);
    EXPECT_TRUE(outcome.justFinishedCleanup);
    EXPECT_FALSE(outcome.justEnteredReplayWorld);
    EXPECT_EQ(sync.phase(), Phase::Idle);
    expectIsolation(false, false, false);
    EXPECT_EQ(fake::replayState(ctx).cancelledLaunchIds, std::vector<std::string>{id});
    EXPECT_EQ(game::client::sessionState(ctx).levelId, "other");
    EXPECT_FALSE(game::client::sessionState(ctx).leaveDone);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "leaveReplayWorld"), 0);
    EXPECT_TRUE(fake::replayState(ctx).deletedLevels.empty());
}

TEST_F(WorldSyncTest, UnavailableRequiredLaunchConfigAbortsBeforeNativeLaunch) {
    format::ByteBuffer items;
    items.writeUnsignedVarInt(1);
    items.writeString("minecraft:stone");
    items.writeByte(1);
    items.writeByte(0);
    items.writeBool(false);
    items.writeVarInt(0);
    items.writeByte(10); // Empty unnamed NBT compound.
    items.writeString("");
    items.writeByte(0);
    ReplayArchiveContext archive;
    archive.initialConfigPackets = {{ids::ItemRegistryPacket, std::string(items.view())}};
    std::string error;
    ASSERT_TRUE(sync.onArchiveOpened(archive, &error)) << error;
    fake::failNextCall(ctx, "prepareReplayLaunchConfig", game::ErrorCode::Unavailable, "registry unavailable");
    ASSERT_FALSE(sync.enterReplayWorld({}, &error));
    EXPECT_EQ(error, "registry unavailable");
    EXPECT_EQ(sync.phase(), Phase::Failed);
    EXPECT_TRUE(sync.worldState().failed);
    EXPECT_TRUE(fake::replayState(ctx).launchConfigCleared);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "launchReplayWorld"), 0);
    expectIsolation(false, false, false);
}

TEST_F(WorldSyncTest, PropagatesLaunchFailureUntilReset) {
    ASSERT_TRUE(sync.enterReplayWorld({}));
    auto const id = std::get<0>(game::world::launchStatus(ctx)).levelId;
    fake::setLaunchWorldStatus(ctx, {Launch::Failed, id, "launch refused"});
    auto const result = sync.tickWorldLifecycle(0.05f);
    EXPECT_TRUE(result.launchFailed);
    EXPECT_EQ(result.failureReason, "launch refused");
    ASSERT_EQ(sync.phase(), Phase::CleaningUp);
    EXPECT_TRUE(sync.worldState().failed);
    EXPECT_FALSE(sync.worldState().ready);
    expectIsolation(false, false, false);
    // A dispatched launch owns a temporary level until cleanup completes.
    fake::setSessionState(ctx, session);
    for (int i = 0; i < 3; ++i) {
        EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
        EXPECT_TRUE(sync.worldState().failed);
    }
    ASSERT_TRUE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_EQ(fake::replayState(ctx).deletedLevels, std::vector<std::string>{id});
    EXPECT_EQ(sync.phase(), Phase::Idle);
    EXPECT_TRUE(sync.worldState().failed);
    sync.reset();
    EXPECT_FALSE(sync.worldState().failed);
}

TEST_F(WorldSyncTest, ImmediateLaunchRejectionFailsWithoutCleanupUntilReset) {
    fake::failNextCall(ctx, "launchReplayWorld", game::ErrorCode::Failed, "launch refused");
    std::string error;
    ASSERT_FALSE(sync.enterReplayWorld({}, &error));
    EXPECT_EQ(error, "launch refused");
    EXPECT_EQ(sync.phase(), Phase::Failed);
    EXPECT_TRUE(sync.worldState().failed);
    EXPECT_FALSE(sync.worldState().ready);
    expectIsolation(false, false, false);
    sync.reset();
    EXPECT_FALSE(sync.worldState().failed);
}

TEST_F(WorldSyncTest, RetriesFailedAckAtOneSecondIntervalsAndRequiresTwoStableUpdates) {
    join();
    EXPECT_EQ(sync.ensureDimension(0), Ensure::Ready);
    ASSERT_EQ(sync.ensureDimension(1), Ensure::Pending);
    expectIsolation(true, true, false);
    arrive(true);
    fake::failNextReplayCall(ctx, "retryDimensionChangeAck");
    auto const attempts = [&] { return std::ranges::count(fake::traceSnapshot(ctx), "retryDimensionChangeAck"); };
    at(999);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    EXPECT_EQ(attempts(), 0);
    at(1000);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    EXPECT_EQ(attempts(), 1);
    at(1999);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    EXPECT_EQ(attempts(), 1);
    at(2000);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    EXPECT_EQ(attempts(), 2);
    EXPECT_TRUE(sync.worldState().dimensionTransitionPending);
    at(2050);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    at(2100);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Completed);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Idle);
    EXPECT_EQ(sync.currentDimensionId(), 1);
    expectIsolation(true, true, true);
}

TEST_F(WorldSyncTest, StaleSessionInterruptsConsecutiveDimensionConfirmations) {
    join();
    ASSERT_EQ(sync.ensureDimension(1), Ensure::Pending);
    arrive(false);
    auto const current = std::get<0>(game::world::dimensionStatus(ctx));
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    auto stale = current;
    --stale.sessionId;
    fake::setDimensionChangeStatus(ctx, stale);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    fake::setDimensionChangeStatus(ctx, current);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Completed);
    EXPECT_FALSE(sync.dimensionTransitionFailed());
}

TEST_F(WorldSyncTest, DimensionTimeoutLatchesAtThirtySecondsUntilTrackingReset) {
    join();
    ASSERT_EQ(sync.ensureDimension(1), Ensure::Pending);
    at(29999);
    EXPECT_EQ(sync.ensureDimension(1), Ensure::Pending);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    at(30000);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Failed);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Idle);
    EXPECT_TRUE(sync.dimensionTransitionFailed());
    EXPECT_TRUE(sync.worldState().failed);
    EXPECT_FALSE(sync.worldState().ready);
    sync.resetDimensionTracking();
    EXPECT_FALSE(sync.dimensionTransitionFailed());
    EXPECT_TRUE(sync.worldState().ready);
}

TEST_F(WorldSyncTest, ResetCancelsPendingDimensionAndClearsIsolation) {
    join();
    ASSERT_EQ(sync.ensureDimension(1), Ensure::Pending);
    ASSERT_EQ(std::get<0>(game::world::dimensionStatus(ctx)).progress, Launch::Pending);
    expectIsolation(true, true, false);
    sync.reset();
    EXPECT_EQ(std::get<0>(game::world::dimensionStatus(ctx)).progress, Launch::Idle);
    EXPECT_FALSE(sync.isDimensionTransitionPending());
    expectIsolation(false, false, false);
}

TEST_F(WorldSyncTest, AllowsLiveServerInNonSpectatorModeWithoutDimensionTransition) {
    join();
    auto expectMode = [&](bool suppress, bool dimTransition) {
        auto const state = fake::replayState(ctx).simulation;
        EXPECT_TRUE(state.isolated);
        EXPECT_TRUE(state.joined);
        EXPECT_EQ(state.suppressServerSubTick, suppress);
        EXPECT_EQ(state.dimensionTransitionPending, dimTransition);
    };

    // Joined Spectator (gameType == 6).
    expectMode(true, false);

    // Switch to Creative (gameType == 1).
    session.gameType = 1;
    fake::setSessionState(ctx, session);
    sync.setSimulationMode(sync.simulationMode());
    expectMode(false, false);

    // Switch back to Spectator (gameType == 6).
    session.gameType = 6;
    fake::setSessionState(ctx, session);
    sync.setSimulationMode(sync.simulationMode());
    expectMode(true, false);

    // During dimension transition even in Spectator (gameType == 6).
    ASSERT_EQ(sync.ensureDimension(1), Ensure::Pending);
    expectMode(false, true);

    // Reset dimension transition and verify playerAvailable == false with gameType == 0 stays suppressed.
    sync.resetDimensionTracking();
    expectMode(true, false);
    session.gameType        = 0;
    session.playerAvailable = false;
    fake::setSessionState(ctx, session);
    sync.setSimulationMode(sync.simulationMode());
    expectMode(true, false);
}

TEST_F(WorldSyncTest, NonSpectatorAndDimensionTransitionMatrix) {
    join();
    ASSERT_EQ(sync.ensureDimension(1), Ensure::Pending);
    for (bool transition : {true, false}) {
        if (!transition) sync.resetDimensionTracking();
        ASSERT_EQ(sync.isDimensionTransitionPending(), transition);
        for (int gameType : {6, 1, 0, -1}) {
            for (bool available : {false, true}) {
                session.gameType        = gameType;
                session.playerAvailable = available;
                fake::setSessionState(ctx, session);
                // A real dimension change needs server ticks even while the player is unavailable.
                for (bool paused : {false, true}) {
                    for (bool levelPaused : {false, true}) {
                        for (bool exporting : {false, true}) {
                            auto mode           = sync.simulationMode();
                            mode.paused         = paused;
                            mode.levelPaused    = levelPaused;
                            mode.exportTimeline = exporting;
                            sync.setSimulationMode(mode);

                            bool const live  = available && !exporting && (gameType == 1 || gameType == 0);
                            auto const state = fake::replayState(ctx).simulation;
                            EXPECT_TRUE(state.joined);
                            EXPECT_TRUE(state.isolated);
                            EXPECT_EQ(state.paused, paused);
                            EXPECT_EQ(state.levelPaused, live ? false : levelPaused);
                            EXPECT_EQ(state.exportTimeline, exporting);
                            EXPECT_EQ(state.dimensionTransitionPending, transition);
                            EXPECT_EQ(state.suppressServerSubTick, !transition && !live);
                        }
                    }
                }
            }
        }
    }
}

TEST_F(WorldSyncTest, MapsPackStatusAndRollsBackPartialMount) {
    playback::testing::ScopedTempDir dir;
    auto const                       file = dir.path() / "replay.zip";
    game::StoragePaths               paths;
    paths.cache = dir.path().string();
    paths.worldsRoot = dir.path().string();
    fake::setStoragePaths(ctx, paths);
    auto        bytes = [](std::string_view s) { return std::vector<uint8_t>(s.begin(), s.end()); };
    std::string error;
    ASSERT_TRUE(
        io::writeArchive(
            file,
            {
                {"resource_packs/index.json",
                 bytes(
                     R"({"formatVersion":1,"packs":[{"uuid":"11111111-1111-1111-1111-111111111111","version":"1.0.0","folder":"abcdef012345"}]})"
                 )},
                {"resource_packs/abcdef012345/manifest.json",
                 bytes(
                     R"({"format_version":2,"header":{"uuid":"11111111-1111-1111-1111-111111111111","version":[1,0,0]}})"
                 )}
    },
            error
        )
    ) << error;
    ASSERT_TRUE(sync.reloadReplayResourcePacks("archive"));
    EXPECT_EQ(sync.serverResourcePackStatus(), Packs::None);
    ReplayArchiveContext archive;
    archive.filePath               = file;
    archive.hasServerResourcePacks = true;
    ASSERT_TRUE(sync.onArchiveOpened(archive, &error)) << error;
    ASSERT_TRUE(sync.reloadReplayResourcePacks(file, &error)) << error;
    EXPECT_EQ(std::get<0>(game::system::activeResourcePacks(ctx)).size(), 1u);
    EXPECT_EQ(sync.serverResourcePackStatus(), Packs::Loaded);
    fake::setMountFailures(ctx, {game::makeError(game::ErrorCode::Failed, {}, "mountResourcePacks", "invalid pack")});
    EXPECT_FALSE(sync.reloadReplayResourcePacks(file, &error));
    EXPECT_EQ(sync.serverResourcePackStatus(), Packs::Failed);
    EXPECT_EQ(error, "Incomplete replay pack mount");
    EXPECT_TRUE(std::get<0>(game::system::activeResourcePacks(ctx)).empty());
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "unmountResourcePacks"), 2);
    fake::setAllCapabilitiesAvailable(ctx, false);
    ASSERT_TRUE(sync.reloadReplayResourcePacks(file));
    EXPECT_EQ(sync.serverResourcePackStatus(), Packs::Unavailable);

    // The launch option enables packs; the opened archive supplies their actual path.
    fake::setAllCapabilitiesAvailable(ctx, true);
    fake::setMountFailures(ctx, {});
    fake::failNextCall(ctx, "launchReplayWorld", game::ErrorCode::Failed, "launch refused");
    fake::clearTrace(ctx);
    EXPECT_FALSE(sync.enterReplayWorld({.replayFile = dir.path() / "missing.zip"}, &error));
    EXPECT_EQ(error, "launch refused");
    auto const calls = fake::traceSnapshot(ctx);
    EXPECT_EQ(std::ranges::count(calls, "mountResourcePacks"), 1);
    EXPECT_EQ(std::ranges::count(calls, "unmountResourcePacks"), 1);
    EXPECT_TRUE(std::get<0>(game::system::activeResourcePacks(ctx)).empty());
}

TEST_F(WorldSyncTest, FinishesCleanupImmediatelyWhenWorldDirectoryRemovedSynchronously) {
    playback::testing::ScopedTempDir dir;
    game::StoragePaths               paths;
    paths.worldsRoot = dir.path().string();
    fake::setStoragePaths(ctx, paths);

    join();
    auto const worldDir = dir.path() / session.levelId;
    std::filesystem::create_directories(worldDir / "db");
    ASSERT_TRUE(std::filesystem::exists(worldDir));

    sync.leaveReplayWorld();
    EXPECT_EQ(sync.phase(), Phase::Leaving);
    sync.tickWorldLifecycle(0.05f);
    ASSERT_EQ(sync.phase(), Phase::CleaningUp);
    ASSERT_EQ(fake::replayState(ctx).deletedLevels, std::vector<std::string>{session.levelId});

    // Simulate synchronous native remove_all having removed the world directory.
    std::filesystem::remove_all(worldDir);
    ASSERT_FALSE(std::filesystem::exists(worldDir));

    auto const outcome = sync.tickWorldLifecycle(0.01f);
    EXPECT_TRUE(outcome.justFinishedCleanup);
    EXPECT_EQ(sync.phase(), Phase::Idle);
    EXPECT_FALSE(sync.worldState().active);
}

TEST_F(WorldSyncTest, OrphanSweepRetriesBusyAndTransientFailuresWithCooldown) {
    playback::testing::ScopedTempDir dir;
    game::StoragePaths               paths;
    paths.worldsRoot = dir.path().string();
    fake::setStoragePaths(ctx, paths);

    auto const staleId = createReplayWorldId();
    std::filesystem::create_directories(dir.path() / staleId);
    auto const deleteAttempts = [&] { return std::ranges::count(fake::traceSnapshot(ctx), "deleteReplayWorld"); };

    fake::clearTrace(ctx);
    fake::failNextCall(ctx, "deleteReplayWorld", game::ErrorCode::Busy, "sharing violation");
    at(0);
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(deleteAttempts(), 1);
    EXPECT_TRUE(fake::replayState(ctx).deletedLevels.empty());

    at(499);
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(deleteAttempts(), 1);

    at(500);
    fake::failNextCall(ctx, "deleteReplayWorld", game::ErrorCode::Failed, "transient error");
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(deleteAttempts(), 2);
    EXPECT_TRUE(fake::replayState(ctx).deletedLevels.empty());

    at(1499);
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(deleteAttempts(), 2);

    at(1500);
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(deleteAttempts(), 3);
    EXPECT_EQ(fake::replayState(ctx).deletedLevels, std::vector<std::string>{staleId});

    at(3000);
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(deleteAttempts(), 3);

    // Bounded retries stop after 5 consecutive non-busy failures.
    sync.reset();
    fake::clearTrace(ctx);
    for (int i = 0; i < 6; ++i) {
        fake::failNextCall(ctx, "deleteReplayWorld", game::ErrorCode::Failed, "persistent error");
        at(10000 + i * 1000);
        sync.tickWorldLifecycle(0.05f);
    }
    EXPECT_EQ(deleteAttempts(), 5);
}

TEST_F(WorldSyncTest, LaunchCancelTimeoutCancelsMatchingRequestAndRearmsOrphanSweep) {
    playback::testing::ScopedTempDir dir;
    game::StoragePaths               paths;
    paths.worldsRoot = dir.path().string();
    fake::setStoragePaths(ctx, paths);
    sync.tickWorldLifecycle(0.05f); // Finish the initial idle sweep before dispatch.
    ASSERT_TRUE(sync.enterReplayWorld({}));
    auto const id = fake::replayState(ctx).launchRequest->levelId;
    sync.leaveReplayWorld();
    for (int i = 0; i < 39; ++i) sync.tickWorldLifecycle(0.25f);
    EXPECT_TRUE(fake::replayState(ctx).cancelledLaunchIds.empty());
    sync.tickWorldLifecycle(0.25f);
    ASSERT_EQ(sync.phase(), Phase::CleaningUp);
    EXPECT_EQ(fake::replayState(ctx).cancelledLaunchIds, std::vector<std::string>{id});
    EXPECT_EQ(std::get<0>(game::world::launchStatus(ctx)).progress, Launch::Idle);
    EXPECT_FALSE(fake::replayState(ctx).launchRequest);
    ASSERT_TRUE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_EQ(fake::replayState(ctx).deletedLevels, std::vector<std::string>{id});

    // Native creation can finish after the initial deletion.
    std::filesystem::create_directories(dir.path() / id);
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(fake::replayState(ctx).deletedLevels, (std::vector<std::string>{id, id}));
    EXPECT_EQ(fake::replayState(ctx).cancelledLaunchIds.size(), 1u);
}

TEST_F(WorldSyncTest, ReturnToStartLifecycleFailedLeaveDoesNotArm) {
    auto const outside = session;
    join();
    fake::failNextCall(ctx, "leaveReplayWorld");
    sync.leaveReplayWorld();
    ASSERT_TRUE(game::client::sessionState(ctx).inWorld);

    // The user leaves independently after the native request failed.
    session = outside;
    showPlayScreen();
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(popAttempts(), 0);
}

TEST_F(WorldSyncTest, ReturnToStartLifecycleNativePauseExitArmsAndPopsPlayScreen) {
    auto const outside = session;
    join();
    ASSERT_EQ(sync.phase(), Phase::Active);

    // Native pause-menu exit clears inWorld/levelId before tickWorldLifecycle observes it.
    session = outside;
    showPlayScreen();
    sync.tickWorldLifecycle(0.05f);
    ASSERT_EQ(sync.phase(), Phase::CleaningUp);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "leaveReplayWorld"), 0);

    // Next tick runs ReturnToStart during cleanup and pops play_screen back to the main menu.
    sync.tickWorldLifecycle(0.05f);
    ASSERT_EQ(popAttempts(), 1);
    EXPECT_TRUE(game::client::sessionState(ctx).screenName.empty());

    session.screenName  = "start_screen";
    session.onStartMenu = true;
    fake::setSessionState(ctx, session);
    sync.tickWorldLifecycle(0.05f);
    at(501);
    showPlayScreen();
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(popAttempts(), 1);
}

TEST_F(WorldSyncTest, ReturnToStartLifecycleNonReplayTakeoverDoesNotArm) {
    auto const outside = session;
    join();
    session.inWorld   = true;
    session.levelId   = "normal_world";
    session.leaveDone = false;
    fake::setSessionState(ctx, session);
    sync.tickWorldLifecycle(0.05f);
    ASSERT_EQ(sync.phase(), Phase::CleaningUp);

    session = outside;
    showPlayScreen();
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(popAttempts(), 0);
}

TEST_F(WorldSyncTest, ReturnToStartLifecycle) {
    joinAndLeaveToIdle();
    showPlayScreen();
    fake::failNextCall(ctx, "popTopScreenIfExpected");
    sync.tickWorldLifecycle(0.05f);
    ASSERT_EQ(popAttempts(), 1);
    EXPECT_EQ(game::client::sessionState(ctx).screenName, "play_screen");

    at(1);
    sync.tickWorldLifecycle(0.05f);
    ASSERT_EQ(popAttempts(), 2);
    EXPECT_TRUE(game::client::sessionState(ctx).screenName.empty());

    session.screenName  = "start_screen";
    session.onStartMenu = true;
    fake::setSessionState(ctx, session);
    sync.tickWorldLifecycle(0.05f);
    at(501);
    showPlayScreen();
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(popAttempts(), 2);
}

TEST_F(WorldSyncTest, ReturnToStartLifecycleWaitsThroughToastAndLongLoading) {
    joinAndLeaveToIdle();
    // The menu can briefly surface before native saving resumes.
    session.screenName       = "play_screen";
    session.screenOpen       = true;
    session.startMenuOnStack = false;
    fake::setSessionState(ctx, session);
    sync.tickWorldLifecycle(0.05f);

    session.screenName = "toast_screen";
    fake::setSessionState(ctx, session);
    sync.tickWorldLifecycle(0.05f);

    session.screenName           = "ui://./hbui/index.html#/play";
    session.startMenuOnStack     = true;
    session.loadingScreenVisible = true;
    fake::setSessionState(ctx, session);
    sync.tickWorldLifecycle(0.05f);
    at(17500);
    sync.tickWorldLifecycle(0.05f);
    ASSERT_EQ(popAttempts(), 0);

    session.loadingScreenVisible = false;
    fake::setSessionState(ctx, session);
    sync.tickWorldLifecycle(0.05f);
    ASSERT_EQ(popAttempts(), 1);
    EXPECT_TRUE(game::client::sessionState(ctx).screenName.empty());

    session.screenName  = "start_screen";
    session.onStartMenu = true;
    fake::setSessionState(ctx, session);
    sync.tickWorldLifecycle(0.05f);
    at(18001);
    showPlayScreen();
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(popAttempts(), 1);
}

TEST_F(WorldSyncTest, ReturnToStartLifecycleTimeoutDisarms) {
    joinAndLeaveToIdle();
    session.screenName       = "play_screen";
    session.screenOpen       = true;
    session.startMenuOnStack = false;
    fake::setSessionState(ctx, session);
    sync.tickWorldLifecycle(0.05f);
    at(15000);
    showPlayScreen();
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(popAttempts(), 0);

    // Rewind the test clock to distinguish a cleared timer from one still reporting timeout.
    at(14999);
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(popAttempts(), 0);
}

TEST_F(WorldSyncTest, ReturnToStartLifecycleResetDisarms) {
    joinAndLeaveToIdle();
    sync.reset();
    showPlayScreen();
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(popAttempts(), 0);
}

TEST_F(WorldSyncTest, ReturnToStartLifecycleSharesPopCooldownAndAttemptWithReload) {
    joinAndLeaveToIdle();
    ASSERT_TRUE(sync.schedulePendingReload("archive", 42));
    showPlayScreen();
    fake::failNextCall(ctx, "popTopScreenIfExpected");
    sync.tickWorldLifecycle(0.05f);
    ASSERT_EQ(popAttempts(), 1);
    EXPECT_FALSE(sync.takePendingReload());
    EXPECT_EQ(popAttempts(), 1);

    at(1);
    sync.tickWorldLifecycle(0.05f);
    ASSERT_EQ(popAttempts(), 2);
    showPlayScreen();
    at(500);
    sync.tickWorldLifecycle(0.05f);
    EXPECT_FALSE(sync.takePendingReload());
    EXPECT_EQ(popAttempts(), 2);

    // Let reload see the next screen first, then check the cooldown in the other direction.
    at(501);
    session.startMenuOnStack = false;
    fake::setSessionState(ctx, session);
    sync.tickWorldLifecycle(0.05f);
    showPlayScreen();
    EXPECT_FALSE(sync.takePendingReload());
    ASSERT_EQ(popAttempts(), 3);
    showPlayScreen();
    at(1000);
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(popAttempts(), 3);
    at(1001);
    sync.tickWorldLifecycle(0.05f);
    EXPECT_EQ(popAttempts(), 4);
    EXPECT_TRUE(sync.hasPendingReload());
}

TEST_F(WorldSyncTest, PendingReloadRequiresActualStartMenuReadyModelAndNoScheduledPops) {
    ASSERT_TRUE(sync.schedulePendingReload("archive", 42));
    PendingReloadAction action{};
    auto expectWait = [&] {
        fake::setSessionState(ctx, session);
        EXPECT_FALSE(sync.takePendingReload({}, &action));
        EXPECT_EQ(action, PendingReloadAction::Wait);
        EXPECT_TRUE(sync.hasPendingReload());
    };
    session.onStartMenu      = false;
    session.screenModelReady = true;
    expectWait();
    session.onStartMenu      = true;
    session.screenModelReady = false;
    expectWait();
    session.screenModelReady  = true;
    session.scheduledPopCount = 1;
    expectWait();
    session.scheduledPopCount = 0;
    fake::setSessionState(ctx, session);
    ASSERT_TRUE(sync.takePendingReload({}, &action));
    EXPECT_EQ(action, PendingReloadAction::StartReplay);
}

TEST_F(WorldSyncTest, PendingReloadWaitsForMenuConsumesOnceAndExpires) {
    EXPECT_FALSE(sync.schedulePendingReload({}, 5));
    ASSERT_TRUE(sync.schedulePendingReload("archive", -2));
    PendingReloadInputs menu;
    menu.startMenuOnStack = true;
    PendingReloadAction action{};
    EXPECT_FALSE(sync.takePendingReload(menu, &action));
    EXPECT_EQ(action, PendingReloadAction::PopToStartMenu);
    EXPECT_FALSE(sync.takePendingReload(menu, &action));
    EXPECT_EQ(action, PendingReloadAction::Wait);
    EXPECT_TRUE(sync.hasPendingReload());
    session.onStartMenu      = true;
    session.screenModelReady = true;
    fake::setSessionState(ctx, session);
    auto const reload = sync.takePendingReload({}, &action);
    ASSERT_TRUE(reload);
    EXPECT_EQ(action, PendingReloadAction::StartReplay);
    EXPECT_EQ(reload->filePath, "archive");
    EXPECT_EQ(reload->restoreTick, 0);
    EXPECT_FALSE(sync.hasPendingReload());
    EXPECT_FALSE(sync.takePendingReload());
    ASSERT_TRUE(sync.schedulePendingReload("archive", 42));
    at(10000);
    EXPECT_FALSE(sync.takePendingReload({}, &action));
    EXPECT_EQ(action, PendingReloadAction::AbortTimeout);
    EXPECT_FALSE(sync.hasPendingReload());
}

TEST_F(WorldSyncTest, NetherAndEndBootstrapThroughOverworldAndPreserveTargetSpawnY) {
    struct LaunchCase {
        std::int32_t targetDim;
        std::int32_t targetSpawnY;
        std::int32_t expectedLaunchSpawnY;
        bool         clampOverworldMaxY;
    };
    std::string error;
    for (auto const& c : {
             LaunchCase{1, 110, 110, false},
             LaunchCase{2, 200, 127, true},
         }) {
        if (c.clampOverworldMaxY) {
            ReplayArchiveContext archive;
            archive.snapshotContexts = {
                {.dimensionId = 2, .dimensionMinHeight = 0, .dimensionMaxHeight = 256},
                {.dimensionId = 0, .dimensionMinHeight = -64, .dimensionMaxHeight = 128},
            };
            ASSERT_TRUE(sync.onArchiveOpened(archive, &error)) << error;
        }
        ASSERT_TRUE(sync.enterReplayWorld({
            .spawnX             = 12,
            .spawnY             = c.targetSpawnY,
            .spawnZ             = -7,
            .initialDimensionId = c.targetDim,
        }));
        auto const launchRequest = fake::replayState(ctx).launchRequest;
        ASSERT_TRUE(launchRequest);
        EXPECT_EQ(launchRequest->initialDimensionId, 0);
        EXPECT_EQ(launchRequest->spawnX, 12);
        EXPECT_EQ(launchRequest->spawnY, c.expectedLaunchSpawnY);
        EXPECT_EQ(launchRequest->spawnZ, -7);

        ready();
        EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
        auto const activeTick = sync.tickWorldLifecycle(0.25f);
        EXPECT_FALSE(activeTick.justEnteredReplayWorld);
        EXPECT_EQ(sync.phase(), Phase::Active);
        EXPECT_TRUE(sync.isDimensionTransitionPending());
        EXPECT_FALSE(sync.worldState().ready);
        EXPECT_TRUE(sync.worldState().transitioning);

        auto const dimReq = fake::replayState(ctx).dimensionRequest;
        ASSERT_TRUE(dimReq);
        EXPECT_EQ(dimReq->targetDimensionId, c.targetDim);
        EXPECT_FLOAT_EQ(dimReq->spawnPos.x, 12.0f);
        EXPECT_FLOAT_EQ(dimReq->spawnPos.y, static_cast<float>(c.targetSpawnY));
        EXPECT_FLOAT_EQ(dimReq->spawnPos.z, -7.0f);

        session.guard.dimensionId = c.targetDim;
        fake::setSessionState(ctx, session);
        fake::setDimensionChangeStatus(ctx, {Launch::Ready, session.guard.sessionId, c.targetDim, false, {}});
        auto const pendingTick = sync.tickWorldLifecycle(0.25f);
        EXPECT_EQ(pendingTick.dimension, Poll::Pending);
        EXPECT_FALSE(pendingTick.justEnteredReplayWorld);
        EXPECT_FALSE(sync.worldState().ready);

        auto const arrivedTick = sync.tickWorldLifecycle(0.25f);
        EXPECT_EQ(arrivedTick.dimension, Poll::Completed);
        EXPECT_TRUE(arrivedTick.justEnteredReplayWorld);
        EXPECT_TRUE(sync.worldState().ready);
        EXPECT_FALSE(sync.worldState().transitioning);
        EXPECT_EQ(sync.currentDimensionId(), c.targetDim);

        sync.leaveReplayWorld();
        sync.tickWorldLifecycle(0.25f);
        for (int i = 0; i < 3; ++i) EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
        ASSERT_TRUE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
        session = game::client::sessionState(ctx);
        sync.reset();
    }
}

TEST_F(WorldSyncTest, LeavingTimeoutForAwaitLaunchAndHardTimeoutForStuckLeave) {
    auto countLogs = [&](char const* needle) {
        return std::ranges::count_if(fake::logMessages(ctx), [&](std::string const& message) {
            return message.find(needle) != std::string::npos;
        });
    };
    constexpr char kCancelTimeoutLog[]   = "Timed out waiting for cancelled replay launch";
    constexpr char kRetainOwnershipLog[] = "retaining teardown ownership";

    // Normal kAwaitLaunchCancelTimeoutSec (10s).
    ASSERT_TRUE(sync.enterReplayWorld({}));
    auto const firstId = fake::replayState(ctx).launchRequest->levelId;
    session            = game::client::sessionState(ctx);
    session.leaveDone  = true;
    fake::setSessionState(ctx, session);
    sync.leaveReplayWorld();
    ASSERT_EQ(sync.phase(), Phase::Leaving);
    for (int i = 0; i < 39; ++i) {
        sync.tickWorldLifecycle(0.25f);
        EXPECT_EQ(sync.phase(), Phase::Leaving);
    }
    EXPECT_EQ(countLogs(kCancelTimeoutLog), 0);
    sync.tickWorldLifecycle(0.25f);
    EXPECT_EQ(countLogs(kCancelTimeoutLog), 1);
    ASSERT_EQ(sync.phase(), Phase::CleaningUp);
    for (int i = 0; i < 3; ++i) EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_TRUE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_EQ(sync.phase(), Phase::Idle);
    EXPECT_TRUE(fake::replayState(ctx).launchConfigCleared);
    EXPECT_EQ(fake::replayState(ctx).deletedLevels, std::vector<std::string>{firstId});

    // Shorter kShutdownLaunchCancelTimeoutSec (3s) via reset().
    sync.reset();
    ASSERT_TRUE(sync.enterReplayWorld({}));
    auto const secondId = fake::replayState(ctx).launchRequest->levelId;
    session             = game::client::sessionState(ctx);
    session.leaveDone   = true;
    fake::setSessionState(ctx, session);
    sync.reset();
    ASSERT_EQ(sync.phase(), Phase::Leaving);
    for (int i = 0; i < 11; ++i) {
        sync.tickWorldLifecycle(0.25f);
        EXPECT_EQ(sync.phase(), Phase::Leaving);
    }
    EXPECT_EQ(countLogs(kCancelTimeoutLog), 1);
    sync.tickWorldLifecycle(0.25f);
    EXPECT_EQ(countLogs(kCancelTimeoutLog), 2);
    ASSERT_EQ(sync.phase(), Phase::CleaningUp);
    for (int i = 0; i < 3; ++i) EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_TRUE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_EQ(sync.phase(), Phase::Idle);
    EXPECT_TRUE(fake::replayState(ctx).launchConfigCleared);
    EXPECT_EQ(fake::replayState(ctx).deletedLevels.back(), secondId);

    // Stuck !canDelete retains teardown ownership in CleaningUp at kLeaveHardTimeoutSec (35s).
    sync.reset();
    session = game::client::sessionState(ctx);
    join();
    auto const stuckLevelId = session.levelId;
    fake::clearTrace(ctx);
    auto const stuckSession = session;
    sync.leaveReplayWorld();
    fake::setSessionState(ctx, stuckSession);
    ASSERT_EQ(sync.phase(), Phase::Leaving);
    ASSERT_FALSE(stuckSession.leaveDone);
    for (int i = 0; i < 139; ++i) {
        if (i == 119) fake::failNextCall(ctx, "leaveReplayWorld", game::ErrorCode::Busy, "still leaving");
        EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
        EXPECT_EQ(sync.phase(), Phase::Leaving);
    }
    auto const hard = sync.tickWorldLifecycle(0.25f);
    EXPECT_FALSE(hard.justFinishedCleanup);
    EXPECT_EQ(sync.phase(), Phase::CleaningUp);
    EXPECT_TRUE(sync.worldState().active);
    EXPECT_TRUE(fake::replayState(ctx).launchConfigCleared);
    EXPECT_EQ(countLogs(kRetainOwnershipLog), 1);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "leaveReplayWorld"), 2);
    std::string relaunchErr;
    EXPECT_FALSE(sync.enterReplayWorld({}, &relaunchErr));

    // Once native teardown actually finishes, retained ownership completes deletion and returns to Idle.
    session                 = stuckSession;
    session.inWorld         = false;
    session.inServer        = false;
    session.localServerBusy = false;
    session.leaveDone       = true;
    fake::setSessionState(ctx, session);
    for (int i = 0; i < 3; ++i) EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_TRUE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_EQ(sync.phase(), Phase::Idle);
    EXPECT_FALSE(sync.worldState().active);
    EXPECT_EQ(fake::replayState(ctx).deletedLevels.back(), stuckLevelId);
}

TEST_F(WorldSyncTest, LocalServerBusyBlocksRelaunchAndCleanupUntilIdle) {
    session                 = game::client::sessionState(ctx);
    session.inWorld         = false;
    session.inServer        = false;
    session.leaveDone       = true;
    session.localServerBusy = true;
    fake::setSessionState(ctx, session);

    std::string error;
    EXPECT_FALSE(sync.enterReplayWorld({}, &error));
    EXPECT_EQ(error, "local server teardown pending");

    session.localServerBusy = false;
    fake::setSessionState(ctx, session);
    join();
    auto const levelId = session.levelId;
    sync.leaveReplayWorld();
    session                 = game::client::sessionState(ctx);
    session.inWorld         = false;
    session.inServer        = false;
    session.leaveDone       = true;
    session.localServerBusy = true;
    fake::setSessionState(ctx, session);
    fake::clearTrace(ctx);

    for (int i = 0; i < 125; ++i) {
        EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
        EXPECT_EQ(sync.phase(), Phase::Leaving);
    }
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "deleteReplayWorld"), 0);
    EXPECT_FALSE(sync.enterReplayWorld({}, &error));

    session.localServerBusy = false;
    fake::setSessionState(ctx, session);
    sync.tickWorldLifecycle(0.25f);
    ASSERT_EQ(sync.phase(), Phase::CleaningUp);
    for (int i = 0; i < 3; ++i) EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_TRUE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_EQ(sync.phase(), Phase::Idle);
    EXPECT_EQ(fake::replayState(ctx).deletedLevels, std::vector<std::string>{levelId});
}

TEST_F(WorldSyncTest, MissingPackIndexFallsBackWhileCorruptIndexFailsLaunch) {
    playback::testing::ScopedTempDir dir;
    game::StoragePaths               paths;
    paths.cache      = dir.path().string();
    paths.worldsRoot = dir.path().string();
    fake::setStoragePaths(ctx, paths);
    auto bytes = [](std::string_view s) { return std::vector<uint8_t>(s.begin(), s.end()); };

    format::ByteBuffer stack;
    stack.writeUnsignedVarInt(1);
    stack.writeString("11111111-1111-1111-1111-111111111111");
    stack.writeString("1.0.0");
    stack.writeString("");
    std::string const stackPayload(stack.view());

    auto const  corruptZip = dir.path() / "corrupt.zip";
    auto const  noIndexZip = dir.path() / "no_index.zip";
    std::string error;
    ASSERT_TRUE(io::writeArchive(corruptZip, {{"resource_packs/index.json", bytes("{not-json")}}, error)) << error;
    ASSERT_TRUE(io::writeArchive(noIndexZip, {{"dummy.txt", bytes("ok")}}, error)) << error;

    ReplayArchiveContext corruptArchive;
    corruptArchive.filePath               = corruptZip;
    corruptArchive.hasServerResourcePacks = true;
    corruptArchive.initialConfigPackets   = {
        {ids::ResourcePackStack, stackPayload}
    };
    ASSERT_TRUE(sync.onArchiveOpened(corruptArchive, &error)) << error;
    EXPECT_FALSE(sync.enterReplayWorld({.replayFile = corruptZip}, &error));
    EXPECT_EQ(sync.phase(), Phase::Failed);
    EXPECT_EQ(sync.serverResourcePackStatus(), Packs::Failed);
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(fake::replayState(ctx).launchRequest);

    sync.reset();
    ReplayArchiveContext missingIndexArchive;
    missingIndexArchive.filePath               = noIndexZip;
    missingIndexArchive.hasServerResourcePacks = true;
    missingIndexArchive.initialConfigPackets   = {
        {ids::ResourcePackStack, stackPayload}
    };
    ASSERT_TRUE(sync.onArchiveOpened(missingIndexArchive, &error)) << error;
    ASSERT_TRUE(sync.enterReplayWorld({.replayFile = noIndexZip}, &error)) << error;
    EXPECT_EQ(sync.phase(), Phase::Launching);
    EXPECT_EQ(sync.serverResourcePackStatus(), Packs::Skipped);
    auto const request = fake::replayState(ctx).launchRequest;
    ASSERT_TRUE(request);
    EXPECT_FALSE(request->enableServerResourcePacks);
}

TEST_F(WorldSyncTest, ModifiedVanillaDimensionsKeepNativeBoundsAndWarnOncePerLaunch) {
    ReplayArchiveContext archive;
    archive.snapshotContexts = {
        {.dimensionId        = 0,
         .dimensionMinHeight = -128,
         .dimensionMaxHeight = 384,
         .dimensionName      = "minecraft:overworld_mod"},
        {.dimensionId = 1, .dimensionMinHeight = 0, .dimensionMaxHeight = 256, .dimensionName = "minecraft:nether_mod"},
    };
    std::string error;
    ASSERT_TRUE(sync.onArchiveOpened(archive, &error)) << error;
    fake::clearTrace(ctx);
    join();

    auto const state = fake::replayState(ctx);
    EXPECT_TRUE(state.installed.empty());
    EXPECT_TRUE(state.registered.empty());
    auto const warnings = std::ranges::count_if(fake::logMessages(ctx), [](std::string const& message) {
        return message.find("Replay cannot override vanilla dimension heights; using native bounds") != std::string::npos;
    });
    EXPECT_EQ(warnings, 1);

    auto const trace = fake::traceSnapshot(ctx);
    EXPECT_EQ(std::ranges::count(trace, "installDimensionDefinition"), 0);
    EXPECT_EQ(std::ranges::count(trace, "registerDimension"), 0);
}

TEST_F(WorldSyncTest, ExportTimelineDoesNotYieldToNonSpectatorGameType) {
    join();
    session.playerAvailable = true;
    for (int gameType : {0, 1, 2, 6}) {
        session.gameType = gameType;
        fake::setSessionState(ctx, session);
        for (bool paused : {false, true}) {
            for (bool levelPaused : {false, true}) {
                auto mode           = sync.simulationMode();
                mode.paused         = paused;
                mode.levelPaused    = levelPaused;
                mode.exportTimeline = true;
                sync.setSimulationMode(mode);

                auto const state = fake::replayState(ctx).simulation;
                EXPECT_TRUE(state.joined);
                EXPECT_TRUE(state.isolated);
                EXPECT_TRUE(state.exportTimeline);
                EXPECT_TRUE(state.suppressServerSubTick);
                EXPECT_EQ(state.paused, paused);
                EXPECT_EQ(state.levelPaused, levelPaused);
            }
        }
    }

    session.gameType = 1;
    fake::setSessionState(ctx, session);
    auto interactive           = sync.simulationMode();
    interactive.levelPaused    = true;
    interactive.exportTimeline = false;
    sync.setSimulationMode(interactive);
    auto const state = fake::replayState(ctx).simulation;
    EXPECT_FALSE(state.exportTimeline);
    EXPECT_FALSE(state.suppressServerSubTick);
    EXPECT_FALSE(state.levelPaused);
}

TEST_F(WorldSyncTest, DispatchLaunchPreparesLaunchConfigBeforeLaunchAndCleanupAndResetClearIt) {
    playback::testing::ScopedTempDir dir;
    auto const                       file = dir.path() / "replay.zip";
    game::StoragePaths               paths;
    paths.cache      = dir.path().string();
    paths.worldsRoot = dir.path().string();
    fake::setStoragePaths(ctx, paths);
    auto        bytes = [](std::string_view s) { return std::vector<uint8_t>(s.begin(), s.end()); };
    std::string error;
    ASSERT_TRUE(
        io::writeArchive(
            file,
            {
                {"resource_packs/index.json",
                 bytes(
                     R"({"formatVersion":1,"packs":[{"uuid":"11111111-1111-1111-1111-111111111111","version":"1.0.0","folder":"abcdef012345"}]})"
                 )},
                {"resource_packs/abcdef012345/manifest.json",
                 bytes(
                     R"({"format_version":2,"header":{"uuid":"11111111-1111-1111-1111-111111111111","version":[1,0,0]}})"
                 )}
            },
            error
        )
    ) << error;

    format::ByteBuffer stack;
    stack.writeUnsignedVarInt(1);
    stack.writeString("11111111-1111-1111-1111-111111111111");
    stack.writeString("1.0.0");
    stack.writeString("");
    std::string const infoPayload  = "packs-info";
    std::string const stackPayload(stack.view());

    ReplayArchiveContext archive;
    archive.filePath               = file;
    archive.hasServerResourcePacks = true;
    archive.initialConfigPackets   = {
        {ids::ResourcePacksInfo, infoPayload },
        {ids::ResourcePackStack, stackPayload},
    };
    ASSERT_TRUE(sync.onArchiveOpened(archive, &error)) << error;

    fake::clearTrace(ctx);
    ASSERT_TRUE(sync.enterReplayWorld({.replayFile = file}, &error)) << error;
    auto const trace      = fake::traceSnapshot(ctx);
    auto const prepareIt  = std::ranges::find(trace, "prepareReplayLaunchConfig");
    auto const launchIt   = std::ranges::find(trace, "launchReplayWorld");
    ASSERT_NE(prepareIt, trace.end());
    ASSERT_NE(launchIt, trace.end());
    EXPECT_LT(prepareIt, launchIt);

    auto const launchedState = fake::replayState(ctx);
    ASSERT_TRUE(launchedState.launchConfig);
    EXPECT_EQ(launchedState.launchConfig->resourcePacksInfo, infoPayload);
    EXPECT_EQ(launchedState.launchConfig->resourcePackStack, stackPayload);
    EXPECT_TRUE(launchedState.launchConfig->enableServerResourcePacks);
    EXPECT_FALSE(launchedState.launchConfigCleared);

    ready();
    EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
    ASSERT_TRUE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);

    auto const clearsBeforeCleanup = fake::replayState(ctx).launchConfigClearCount;
    sync.leaveReplayWorld();
    // worldsRoot exists and the fake never creates the world dir, so deletedOnDisk finishes on the first CleaningUp tick.
    EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    ASSERT_EQ(sync.phase(), Phase::CleaningUp);
    ASSERT_TRUE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_EQ(sync.phase(), Phase::Idle);
    EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);

    auto const cleanedState = fake::replayState(ctx);
    EXPECT_TRUE(cleanedState.launchConfigCleared);
    EXPECT_GT(cleanedState.launchConfigClearCount, clearsBeforeCleanup);

    auto const clearsBeforeReset = cleanedState.launchConfigClearCount;
    sync.reset();
    auto const resetState = fake::replayState(ctx);
    EXPECT_TRUE(resetState.launchConfigCleared);
    EXPECT_EQ(resetState.launchConfigClearCount, clearsBeforeReset + 1);
}

struct PacketStreamerTest : ::testing::Test {
    fake::ScopedFakeContext ctx;
    game::SubChunkPresence  presence{};
    int                     probes{};
    PacketStreamer          stream{ctx.host(), [this](game::WorldGuard g, game::ColumnKey, int8_t y) {
        EXPECT_EQ(g, guard);
        ++probes;
        return y == 4 ? presence : game::SubChunkPresence{game::SubChunkResidency::Resident};
    }};
    game::WorldGuard        guard{};
    uint64_t                requestCount{};

    void SetUp() override {
        fake::setAllCapabilitiesAvailable(ctx, true);
        guard = fake::advanceWorldGuard(ctx, 0);
        stream.configureArchive({});
    }

    static std::string terrainPacket(int x, int z, std::string const& content) {
        std::vector<protocol::SubChunkEntryData> entries(1);
        entries.front().coord              = {0, x, 4, z};
        entries.front().result             = protocol::kSubChunkResultSuccess;
        entries.front().serializedSubChunk = content;
        return protocol::encodeSubChunkPacket(0, x, 4, z, entries);
    }

    void indexTerrain(int x = 3, int z = 5, std::string const& content = "terrain") {
        auto const bytes = terrainPacket(x, z, content);
        ASSERT_FALSE(bytes.empty());
        stream.beginExternalSnapshot(0, {});
        auto const ticket = stream.injectGamePacket(ids::SubChunkPacket, bytes);
        ASSERT_TRUE(ticket);
        EXPECT_EQ(stream.packetTicketState(*ticket), Ticket::Pending);
        stream.endExternalSnapshot();
        ASSERT_EQ(stream.packetTicketState(*ticket), Ticket::Indexed);
        EXPECT_FALSE(stream.isPacketTicketCompleted(*ticket));
        ASSERT_EQ(stream.indexedSubChunkCount(), 1u);
        EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
    }

    void requestTerrain(uint32_t centerX = 2, uint32_t centerZ = 5, uint8_t dx = 1) {
        requestSections(centerX, centerZ, dx, {0});
    }

    void requestSections(uint32_t centerX, uint32_t centerZ, uint8_t dx, std::initializer_list<uint8_t> ys) {
        format::ByteBuffer request;
        request.writeUnsignedInt(0);
        request.writeUnsignedInt(static_cast<uint32_t>(ys.size()));
        for (auto dy : ys) {
            request.writeByte(dx);
            request.writeByte(dy);
            request.writeByte(0);
        }
        request.writeUnsignedInt(centerX);
        request.writeUnsignedInt(4);
        request.writeUnsignedInt(centerZ);
        std::string const requests[]{std::string(request.view())};
        stream.tickSubChunkWaves(0.05f, ++requestCount, requests);
    }

    void expectOriginContent(std::size_t index, std::string const& content) {
        auto const sent = fake::traceSentPackets(ctx);
        ASSERT_LT(index, sent.size());
        EXPECT_EQ(sent[index].packetId, ids::SubChunkPacket);
        std::vector<protocol::SubChunkEntryData> entries;
        ASSERT_TRUE(protocol::parseSubChunkPacketEntries(sent[index].payload, entries));
        ASSERT_EQ(entries.size(), 1u);
        EXPECT_EQ(entries.front().coord, (protocol::SubChunkCoord{0, 0, 4, 0}));
        EXPECT_EQ(entries.front().serializedSubChunk, content);
    }

    void expectRetryDeliveredOnce() {
        EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
        EXPECT_EQ(stream.injectedFailCount(), 1u);
        EXPECT_TRUE(stream.isSettled());
        requestTerrain();
        ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
        stream.pumpOnGameThread();
        EXPECT_EQ(stream.injectedOkCount(), 1u);
        requestTerrain();
        EXPECT_EQ(stream.pendingSubChunkCount(), 0u);
        EXPECT_EQ(fake::traceSentPackets(ctx).size(), 1u);
        EXPECT_TRUE(stream.isSettled());
    }
};

TEST_F(PacketStreamerTest, OrdersConfigurationSnapshotAndGamePacketsAndTracksCompletion) {
    format::SerializedPacket const config[] = {
        {ids::DimensionDataPacket, "dimensions"}
    };
    format::SerializedPacket const snapshot[] = {
        {ids::SetTime,    "snapshot"},
        {ids::MovePlayer, "ignored" }
    };
    stream.injectSnapshotPackets({}, snapshot, config);
    auto const ticket = stream.injectGamePacket(ids::SetTime, "live");
    ASSERT_TRUE(ticket);
    EXPECT_EQ(stream.packetTicketState(*ticket), Ticket::Pending);
    stream.pumpOnGameThread(false);
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
    stream.pumpOnGameThread();
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(sent[0].packetId, ids::DimensionDataPacket);
    EXPECT_EQ(sent[0].payload, "dimensions");
    EXPECT_EQ(sent[1].packetId, ids::SetTime);
    EXPECT_EQ(sent[1].payload, "snapshot");
    EXPECT_EQ(sent[2].packetId, ids::SetTime);
    EXPECT_EQ(sent[2].payload, "live");
    EXPECT_EQ(sent[2].guard, guard);
    EXPECT_EQ(stream.packetTicketState(*ticket), Ticket::Completed);
    EXPECT_FALSE(stream.isInitialSnapshotDrained());
    stream.injectConfigurationPackets(config);
    EXPECT_EQ(stream.pendingNormalCount(), 0u);
    stream.tickSubChunkWaves(0.05f);
    EXPECT_TRUE(stream.isInitialSnapshotDrained());
    EXPECT_TRUE(stream.isSettled());
}

TEST_F(PacketStreamerTest, SnapshotRegistersPlayerBeforeSpawnAndAppliesActorUpdatesInRecordedOrder) {
    format::SerializedPacket const snapshot[] = {
        {ids::SetActorData,         "metadata"},
        {ids::PlayerEquipment,      "held item"},
        {ids::MobArmorEquipment,    "armor"},
        {ids::PlayerSkin,           "skin"},
        {ids::UpdatePlayerGameType, "game type"},
        {ids::AddPlayer,            "spawn"},
        {ids::PlayerList,           "registration"},
    };
    stream.injectSnapshotPackets({}, snapshot);
    stream.pumpOnGameThread(); // PlayerList must finish before the AddPlayer batch.
    stream.pumpOnGameThread();

    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 7u);
    EXPECT_EQ(sent[0].packetId, ids::PlayerList);
    EXPECT_EQ(sent[1].packetId, ids::AddPlayer);
    EXPECT_EQ(sent[2].packetId, ids::SetActorData);
    EXPECT_EQ(sent[3].packetId, ids::PlayerEquipment);
    EXPECT_EQ(sent[4].packetId, ids::MobArmorEquipment);
    EXPECT_EQ(sent[5].packetId, ids::PlayerSkin);
    EXPECT_EQ(sent[6].packetId, ids::UpdatePlayerGameType);
}

TEST_F(PacketStreamerTest, SeekSnapshotSpawnsBothActorsBeforeLinkingThem) {
    stream.injectSnapshotPackets({}, {});
    stream.beginExternalSnapshot(0, {});
    stream.injectGamePacket(ids::AddActor, "rider");
    stream.injectGamePacket(ids::SetActorLink, "link");
    stream.injectGamePacket(ids::AddActor, "mount");
    stream.endExternalSnapshot();
    stream.pumpOnGameThread();

    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(sent[0].packetId, ids::AddActor);
    EXPECT_EQ(sent[0].payload, "rider");
    EXPECT_EQ(sent[1].packetId, ids::AddActor);
    EXPECT_EQ(sent[1].payload, "mount");
    EXPECT_EQ(sent[2].packetId, ids::SetActorLink);
}

TEST_F(PacketStreamerTest, RejectedConfigurationCanRetryAndOnlySuccessfulDeliveryIsDeduplicated) {
    auto const first = stream.enqueueTrackedPacket(ids::BiomeDefinitionList, "biomes", true);
    ASSERT_TRUE(first);
    fake::failNextReplayCall(ctx, "applyPacket");
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.packetTicketState(*first), Ticket::Rejected);
    EXPECT_FALSE(stream.isPacketTicketCompleted(*first));
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
    auto const retry = stream.enqueueTrackedPacket(ids::BiomeDefinitionList, "biomes", true);
    ASSERT_TRUE(retry);
    stream.pumpOnGameThread();
    EXPECT_TRUE(stream.isPacketTicketCompleted(*retry));
    EXPECT_FALSE(stream.enqueueTrackedPacket(ids::BiomeDefinitionList, "biomes", true));
    EXPECT_EQ(fake::traceSentPackets(ctx).size(), 1u);
}

TEST_F(PacketStreamerTest, CoalescesPendingRequestsAndSuppressesAlreadyDeliveredCoordinates) {
    indexTerrain();
    requestTerrain();
    requestTerrain();
    ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
    EXPECT_EQ(stream.subChunkWaveCount(), 1);
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
    stream.pumpOnGameThread();
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.front().packetId, ids::SubChunkPacket);
    EXPECT_EQ(sent.front().guard, guard);
    std::vector<protocol::SubChunkEntryData> entries;
    ASSERT_TRUE(protocol::parseSubChunkPacketEntries(sent.front().payload, entries));
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries.front().coord, (protocol::SubChunkCoord{0, 3, 4, 5}));
    EXPECT_EQ(entries.front().serializedSubChunk, "terrain");
    requestTerrain();
    EXPECT_EQ(stream.discardedSubChunkRequestCount(), 2u);
    EXPECT_EQ(stream.subChunkWaveCount(), 1);
    EXPECT_TRUE(stream.isSettled());
}

TEST_F(PacketStreamerTest, SameCoordinateUpdateInvalidatesDeliveredSubChunkAndSuppressesDuplicates) {
    indexTerrain(0, 0, "V1");
    requestTerrain(0, 0, 0);
    stream.pumpOnGameThread();
    ASSERT_EQ(fake::traceSentPackets(ctx).size(), 1u);
    expectOriginContent(0, "V1");
    requestTerrain(0, 0, 0);
    EXPECT_EQ(stream.pendingSubChunkCount(), 0u);
    EXPECT_EQ(stream.discardedSubChunkRequestCount(), 1u);

    // Update in the same stream: a new snapshot would reset the entire answer cache.
    ASSERT_TRUE(stream.injectGamePacket(ids::SubChunkPacket, terrainPacket(0, 0, "V2")));
    ASSERT_EQ(stream.indexedSubChunkCount(), 1u);
    stream.pumpOnGameThread();
    auto const beforeRequest = fake::traceSentPackets(ctx).size();
    requestTerrain(0, 0, 0);
    ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
    stream.pumpOnGameThread();
    expectOriginContent(beforeRequest, "V2");
    requestTerrain(0, 0, 0);
    stream.pumpOnGameThread();
    EXPECT_EQ(fake::traceSentPackets(ctx).size(), beforeRequest + 1);
    EXPECT_TRUE(stream.isSettled());
}

TEST_F(PacketStreamerTest, QueuedSubChunkResponseCannotOverwriteNewerContentAtSameCoordinate) {
    indexTerrain(0, 0, "V1");
    requestTerrain(0, 0, 0);
    ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
    ASSERT_TRUE(fake::traceSentPackets(ctx).empty());
    ASSERT_TRUE(stream.injectGamePacket(ids::SubChunkPacket, terrainPacket(0, 0, "V2")));
    requestTerrain(0, 0, 0);
    for (int i = 0; i < 4; ++i) stream.pumpOnGameThread();
    ASSERT_TRUE(stream.isSettled());
    auto const count = fake::traceSentPackets(ctx).size();
    ASSERT_GT(count, 0u);
    for (std::size_t i = 0; i < count; ++i) expectOriginContent(i, "V2");
    requestTerrain(0, 0, 0);
    EXPECT_EQ(stream.pendingSubChunkCount(), 0u);
}

TEST_F(PacketStreamerTest, RechecksAnsweredSectionsAndRetriesFailedEvictionResponse) {
    indexTerrain();
    requestTerrain();
    stream.pumpOnGameThread();
    presence = {game::SubChunkResidency::Resident};
    requestTerrain();
    presence = {}; // Busy or an inconclusive probe must preserve the receipt.
    requestTerrain();
    EXPECT_EQ(probes, 2);
    EXPECT_EQ(stream.pendingSubChunkCount(), 0u);
    presence = {game::SubChunkResidency::Missing, true};
    requestTerrain();
    requestTerrain();
    EXPECT_EQ(probes, 3);
    ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
    fake::failNextReplayCall(ctx, "applyPacket");
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.injectedFailCount(), 1u);
    requestTerrain();
    stream.pumpOnGameThread();
    EXPECT_EQ(probes, 3);
    EXPECT_EQ(stream.injectedOkCount(), 2u);
    guard = fake::advanceWorldGuard(ctx, 0);
    requestTerrain();
    EXPECT_EQ(probes, 3);
    EXPECT_EQ(stream.pendingSubChunkCount(), 0u);
}

TEST_F(PacketStreamerTest, MixedRequestOnlyRestoresRecordedPlaceholderAndKeepsResidentAir) {
    std::vector<protocol::SubChunkEntryData> entries(2);
    entries[0].coord = {0, 0, 4, 0};
    entries[0].result = protocol::kSubChunkResultSuccess;
    entries[0].serializedSubChunk = "stone";
    entries[1].coord = {0, 0, 5, 0};
    entries[1].result = protocol::kSubChunkResultSuccessAllAir;
    stream.beginExternalSnapshot(0, {});
    ASSERT_TRUE(stream.injectGamePacket(ids::SubChunkPacket, protocol::encodeSubChunkPacket(0, 0, 4, 0, entries)));
    stream.endExternalSnapshot();
    requestSections(0, 0, 0, {0, 1, 2});
    stream.pumpOnGameThread();
    auto sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 1u);
    entries.clear();
    ASSERT_TRUE(protocol::parseSubChunkPacketEntries(sent.front().payload, entries));
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[1].result, protocol::kSubChunkResultSuccessAllAir);
    presence = {game::SubChunkResidency::Missing};
    requestSections(0, 0, 0, {1, 2, 0});
    stream.pumpOnGameThread();
    EXPECT_EQ(probes, 2);
    expectOriginContent(1, "stone");
}

TEST_F(PacketStreamerTest, NativeReloadUsesExactReceiptAndRestoresMissingBaseOnceBeforeSections) {
    ChunkInjectionQueue queue;
    format::PersistentChunkColumn column;
    column.dimensionId = 0;
    column.minimumSubChunkY = 4;
    column.chunkX = column.chunkZ = 0;
    column.biomesAndBorders = "biomes";
    column.subChunks.push_back({.serializedSubChunk = "stone"});
    column.subChunks.push_back({.offsetY = 1, .allAir = true});
    auto encoded = protocol::encodePersistentChunkPackets(column);
    ASSERT_TRUE(queue.enqueue(0, {{ids::FullChunkData, encoded.levelChunkPayload},
                                  {ids::SubChunkPacket, encoded.subChunkPayload}}, true));
    stream.bindNativeTerrain(&queue, guard);
    std::vector<int> calls;
    bool ready = false;
    bool notify = true;
    ChunkDispatchHooks hooks;
    hooks.isColumnReady = [&](int, int, int) { return ready; };
    hooks.dispatchPacket = [&](uint16_t id, std::string_view bytes) {
        EXPECT_EQ(id, ids::FullChunkData);
        EXPECT_EQ(bytes, encoded.levelChunkPayload);
        calls.push_back(0);
        ready = true;
        return true;
    };
    hooks.applySubChunk = [&](std::string_view bytes) {
        std::vector<protocol::SubChunkEntryData> entries;
        if (!protocol::parseSubChunkPacketEntries(bytes, entries)) return SubChunkApplyResult::Failed;
        for (auto const& entry : entries) calls.push_back(entry.coord.y);
        return SubChunkApplyResult::Applied;
    };
    hooks.notifySubChunkLoaded = [&](int, int, int, int8_t y) {
        EXPECT_FALSE(queue.canReload(0, 0, 0, y));
        calls.push_back(-y);
        return notify;
    };
    hooks.markChunkDirty = [](int, int, int) { return true; };
    auto drain = [&] { return queue.drain({}, false, 0, hooks); };
    EXPECT_FALSE(queue.invalidateReceipt(0, 0, 0, 4));
    ASSERT_EQ(drain(), ChunkDrainStatus::CompletedYieldOneTick);
    EXPECT_EQ(calls, (std::vector<int>{0, 4, 5, -4, -5}));
    calls.clear();
    requestTerrain(0, 0, 0);
    EXPECT_TRUE(queue.isSettled());
    presence = {game::SubChunkResidency::Missing};
    requestSections(0, 0, 0, {0, 1, 2});
    requestTerrain(0, 0, 0);
    EXPECT_EQ(queue.pendingPacketCount(), 1u);
    EXPECT_FALSE(queue.canReload(0, 0, 0, 4));
    EXPECT_TRUE(queue.canReload(0, 0, 0, 5));
    ASSERT_EQ(drain(), ChunkDrainStatus::Completed);
    EXPECT_EQ(calls, (std::vector<int>{4, -4}));
    calls.clear();
    ready = false;
    presence = {game::SubChunkResidency::Missing, true};
    requestTerrain(0, 0, 0);
    ASSERT_TRUE(queue.reloadMissing(0, 0, 0, 5, true));
    ASSERT_EQ(queue.pendingPacketCount(), 3u);
    ASSERT_EQ(drain(), ChunkDrainStatus::Completed);
    EXPECT_EQ(calls, (std::vector<int>{0, 4, 5, -4, -5}));
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
    ASSERT_TRUE(queue.invalidateReceipt(0, 0, 0, 5));
    EXPECT_FALSE(queue.invalidateReceipt(0, 0, 0, 5));
    ASSERT_TRUE(queue.reloadMissing(0, 0, 0, 4, false));
    notify = false;
    EXPECT_EQ(drain(), ChunkDrainStatus::Failed);
    EXPECT_TRUE(queue.isSettled());
    EXPECT_FALSE(queue.invalidateReceipt(0, 0, 0, 4));

    notify = true;
    ASSERT_TRUE(queue.enqueue(0, {{ids::SubChunkPacket, encoded.subChunkPayload}}, false));
    ASSERT_EQ(drain(), ChunkDrainStatus::Completed);
    EXPECT_FALSE(queue.reloadMissing(0, 0, 0, 4, true)); // No cached base in this generation.
    EXPECT_TRUE(queue.canReload(0, 0, 0, 4));
    EXPECT_TRUE(queue.isSettled());
}

struct NativeSubChunkRequestTest : PacketStreamerTest {
    ChunkInjectionQueue queue;
    ChunkDispatchHooks  hooks;

    void SetUp() override {
        PacketStreamerTest::SetUp();
        format::PersistentChunkColumn column;
        column.dimensionId      = 0;
        column.minimumSubChunkY = 4;
        column.chunkX = column.chunkZ = 0;
        column.biomesAndBorders = "biomes";
        column.subChunks.push_back({.serializedSubChunk = "stone"});
        column.subChunks.push_back({.offsetY = 1, .allAir = true});
        auto const encoded = protocol::encodePersistentChunkPackets(column);
        ASSERT_TRUE(queue.enqueue(0, {{ids::SubChunkPacket, encoded.subChunkPayload}}, false));
        hooks.isColumnReady        = [](int, int, int) { return true; };
        hooks.applySubChunk        = [](std::string_view) { return SubChunkApplyResult::Applied; };
        hooks.notifySubChunkLoaded = [](int, int, int, int8_t) { return true; };
        hooks.markChunkDirty       = [](int, int, int) { return true; };
        ASSERT_EQ(queue.drain({}, false, 0, hooks), ChunkDrainStatus::Completed);
        stream.bindNativeTerrain(&queue, guard);
    }

    void removeReceipt() {
        ASSERT_TRUE(queue.invalidateReceipt(0, 0, 0, 4));
        ASSERT_FALSE(queue.canReload(0, 0, 0, 4));
        ASSERT_TRUE(queue.canReload(0, 0, 0, 4, true));
    }
};

TEST_F(NativeSubChunkRequestTest, ResidentNeedsRequestReloadsCachedSectionWithoutReceipt) {
    removeReceipt();
    presence = {.state = game::SubChunkResidency::Resident, .sectionReady = false, .needsRequest = true};
    requestTerrain(0, 0, 0);
    ASSERT_EQ(queue.pendingPacketCount(), 1u);
    hooks.applySubChunk = [](std::string_view bytes) {
        std::vector<protocol::SubChunkEntryData> entries;
        if (!protocol::parseSubChunkPacketEntries(bytes, entries) || entries.size() != 1) {
            return SubChunkApplyResult::Failed;
        }
        EXPECT_EQ(entries.front().coord, (protocol::SubChunkCoord{0, 0, 4, 0}));
        EXPECT_EQ(entries.front().serializedSubChunk, "stone");
        return SubChunkApplyResult::Applied;
    };
    ASSERT_EQ(queue.drain({}, false, 0, hooks), ChunkDrainStatus::Completed);
    EXPECT_TRUE(queue.canReload(0, 0, 0, 4));
}

TEST_F(NativeSubChunkRequestTest, MissingSectionStillRequiresReceipt) {
    removeReceipt();
    presence = {.state = game::SubChunkResidency::Missing, .sectionReady = false};
    requestTerrain(0, 0, 0);
    EXPECT_EQ(probes, 1);
    EXPECT_TRUE(queue.isSettled());
    EXPECT_FALSE(queue.canReload(0, 0, 0, 4));
}

TEST_F(NativeSubChunkRequestTest, InProgressSectionDoesNotReloadEvenWithReceipt) {
    ASSERT_TRUE(queue.canReload(0, 0, 0, 4));
    presence = {.state = game::SubChunkResidency::Unknown, .sectionReady = std::nullopt, .needsRequest = false};
    requestTerrain(0, 0, 0);
    EXPECT_EQ(probes, 1);
    EXPECT_TRUE(queue.isSettled());
    EXPECT_TRUE(queue.canReload(0, 0, 0, 4));
}

TEST_F(NativeSubChunkRequestTest, BusyColumnBlocksUnreceiptedReloadOfAnotherSection) {
    removeReceipt();
    // Only Y=5 is queued, so a duplicate-packet check cannot account for blocking Y=4.
    ASSERT_TRUE(queue.reloadMissing(0, 0, 0, 5, false));
    ASSERT_TRUE(queue.canReload(0, 0, 0, 4, true));
    hooks.applySubChunk = [](std::string_view) { return SubChunkApplyResult::Busy; };
    ASSERT_EQ(queue.drain({}, false, 0, hooks), ChunkDrainStatus::StreamingContinue);
    EXPECT_FALSE(queue.canReload(0, 0, 0, 4, true));
    EXPECT_FALSE(queue.reloadMissing(0, 0, 0, 4, false, true));
    presence = {.state = game::SubChunkResidency::Resident, .sectionReady = false, .needsRequest = true};
    requestTerrain(0, 0, 0);
    EXPECT_EQ(probes, 1);
    EXPECT_EQ(queue.pendingPacketCount(), 1u);
    hooks.applySubChunk = [](std::string_view) { return SubChunkApplyResult::Applied; };
    ASSERT_EQ(queue.drain({}, false, 1, hooks), ChunkDrainStatus::Completed);
    EXPECT_TRUE(queue.canReload(0, 0, 0, 4, true));
}

TEST_F(PacketStreamerTest, FailedSubChunkSendReleasesCoordinateForRetry) {
    indexTerrain();
    requestTerrain();
    ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
    fake::failNextReplayCall(ctx, "applyPacket");
    stream.pumpOnGameThread();
    expectRetryDeliveredOnce();
}

TEST_F(PacketStreamerTest, StaleWorldGuardReleasesSubChunkForCurrentSession) {
    indexTerrain();
    requestTerrain();
    ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
    auto stale = guard;
    --stale.sessionId;
    stream.pumpOnGameThread(stale);
    expectRetryDeliveredOnce();
}

TEST_F(PacketStreamerTest, RejectedPostedBatchReleasesPendingSubChunk) {
    indexTerrain();
    requestTerrain();
    auto stale = guard;
    --stale.sessionId;
    stream.dispatchInjectBatch(stale);
    EXPECT_FALSE(stream.hasInFlight());
    expectRetryDeliveredOnce();
}

TEST_F(PacketStreamerTest, InvalidationCancelsPostedAndQueuedWorkAndSettlesAfterReceipt) {
    auto const posted = stream.injectGamePacket(ids::SetTime, "posted");
    ASSERT_TRUE(posted);
    stream.dispatchInjectBatch();
    ASSERT_TRUE(stream.hasInFlight());
    auto const queued = stream.injectGamePacket(ids::SetTime, "queued");
    ASSERT_TRUE(queued);
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.pendingNormalCount(), 1u);
    stream.invalidateGeneration();
    EXPECT_TRUE(stream.isPacketTicketStale(*posted));
    EXPECT_TRUE(stream.isPacketTicketStale(*queued));
    EXPECT_FALSE(stream.isSettled());
    ASSERT_TRUE(fake::runNextTask(ctx));
    EXPECT_FALSE(stream.hasInFlight());
    EXPECT_TRUE(stream.isSettled());
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
    EXPECT_EQ(stream.injectedFailCount(), 0u);
}

TEST_F(PacketStreamerTest, DiscardDropsBufferedSnapshotAndAllowsFreshGeneration) {
    stream.beginExternalSnapshot(0, {});
    auto const buffered = stream.injectGamePacket(ids::SetTime, "old");
    ASSERT_TRUE(buffered);
    EXPECT_FALSE(stream.isSettled());
    stream.discardQueuedDispatches();
    EXPECT_EQ(stream.packetTicketState(*buffered), Ticket::Stale);
    EXPECT_TRUE(stream.isSettled());
    auto const fresh = stream.injectGamePacket(ids::SetTime, "fresh");
    ASSERT_TRUE(fresh);
    stream.pumpOnGameThread();
    EXPECT_TRUE(stream.isPacketTicketCompleted(*fresh));
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.front().payload, "fresh");
}

TEST_F(PacketStreamerTest, RejectedRemovalRestoresAcceptedEntityAndAdvancesRevision) {
    format::ByteBuffer spawn;
    spawn.writeVarInt64(42);
    spawn.writeUnsignedVarInt64(91);
    auto const initial = stream.entityBindingRevision();
    ASSERT_TRUE(stream.injectGamePacket(ids::AddItemActor, spawn.view()));
    stream.pumpOnGameThread();
    EXPECT_GT(stream.entityBindingRevision(), initial);
    EXPECT_EQ(stream.roster().resolveRuntimeId(42), 91u);
    auto const removal = stream.injectGamePacket(ids::RemoveActor, protocol::encodeRemoveActor(42));
    ASSERT_TRUE(removal);
    EXPECT_FALSE(stream.roster().resolveRuntimeId(42));
    auto const speculative = stream.entityBindingRevision();
    fake::failNextReplayCall(ctx, "applyPacket");
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.packetTicketState(*removal), Ticket::Rejected);
    EXPECT_GT(stream.entityBindingRevision(), speculative);
    EXPECT_EQ(stream.roster().resolveRuntimeId(42), 91u);
    stream.discardQueuedDispatches();
    EXPECT_EQ(stream.roster().resolveRuntimeId(42), 91u);
}

TEST_F(PacketStreamerTest, CompatibilityStatsAddOnlyFailuresAndSaturate) {
    ASSERT_TRUE(stream.injectGamePacket(ids::SetTime, "failed"));
    ASSERT_TRUE(stream.injectGamePacket(ids::SetTime, "accepted"));
    fake::failNextReplayCall(ctx, "applyPacket");
    stream.pumpOnGameThread();
    format::ReplayCompatibilityReport report;
    report.droppedPackets = 5;
    report.droppedFrames  = 3;
    stream.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedPackets, 6u);
    EXPECT_EQ(report.droppedFrames, 3u);
    report.droppedPackets = std::numeric_limits<std::uint32_t>::max();
    stream.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedPackets, std::numeric_limits<std::uint32_t>::max());
}

namespace {
std::string hexToBytes(std::string_view hex) {
    auto const nibble = [](char ch) -> uint8_t {
        if (ch >= '0' && ch <= '9') return static_cast<uint8_t>(ch - '0');
        if (ch >= 'a' && ch <= 'f') return static_cast<uint8_t>(10 + ch - 'a');
        if (ch >= 'A' && ch <= 'F') return static_cast<uint8_t>(10 + ch - 'A');
        return 0;
    };
    std::string out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<char>((nibble(hex[i]) << 4) | nibble(hex[i + 1])));
    }
    return out;
}

std::vector<std::string> sentArmorPayloads(game::Context& ctx) {
    std::vector<std::string> out;
    for (auto const& pkt : fake::traceSentPackets(ctx)) {
        if (pkt.packetId == ids::MobArmorEquipment) out.push_back(pkt.payload);
    }
    return out;
}

constexpr uint16_t kPlayerHotbar     = 48;
constexpr uint16_t kInventoryContent = 49;
constexpr uint16_t kInventorySlot    = 50;

std::string hotbarPacket(uint8_t slot, uint8_t container = 0, uint8_t select = 1) {
    return std::string{static_cast<char>(slot), static_cast<char>(container), static_cast<char>(select)};
}

struct InterceptingWorldPacketCap final : game::IWorldPacketCap {
    game::IWorldPacketCap&                                                     base;
    std::function<game::Status(game::WorldGuard, uint16_t, std::string_view)> onApply;

    explicit InterceptingWorldPacketCap(game::IWorldPacketCap& inner) : base(inner) {}

    void setReplayDefaultGameType(std::int32_t gameType) noexcept override {
        base.setReplayDefaultGameType(gameType);
    }

    [[nodiscard]] game::Status applyPacket(game::WorldGuard guard, uint16_t id, std::string_view payload) override {
        if (onApply) return onApply(guard, id, payload);
        return base.applyPacket(guard, id, payload);
    }
};

struct InterceptingPlatformHost final : game::IPlatformHost {
    game::IPlatformHost&       base;
    InterceptingWorldPacketCap packets;

    explicit InterceptingPlatformHost(game::IPlatformHost& inner) : base(inner), packets(inner.worldPackets()) {}

    [[nodiscard]] game::Context&                context() noexcept override { return base.context(); }
    [[nodiscard]] game::Context const&          context() const noexcept override { return base.context(); }
    [[nodiscard]] game::ISystemCap&             system() noexcept override { return base.system(); }
    [[nodiscard]] game::IClientSessionCap&      clientSession() noexcept override { return base.clientSession(); }
    [[nodiscard]] game::IWorldSessionCap&       worldSession() noexcept override { return base.worldSession(); }
    [[nodiscard]] game::IClientPacketCap&       clientPackets() noexcept override { return base.clientPackets(); }
    [[nodiscard]] game::IWorldPacketCap&        worldPackets() noexcept override { return packets; }
    [[nodiscard]] game::IActorAccessCap&        actors() noexcept override { return base.actors(); }
    [[nodiscard]] game::ITerrainAccessCap&      terrain() noexcept override { return base.terrain(); }
    [[nodiscard]] game::IPersistentWorldCap&    persistentWorld() noexcept override { return base.persistentWorld(); }
    [[nodiscard]] game::ICameraPresentationCap& camera() noexcept override { return base.camera(); }
    [[nodiscard]] game::IRenderCap&             render() noexcept override { return base.render(); }
    [[nodiscard]] game::IAudioCap&              audio() noexcept override { return base.audio(); }
};
} // namespace

TEST_F(PacketStreamerTest, SynthesizesArmorFromWave3CerealOnlyInventoryPackets) {
    auto const ridPrefix = hexToBytes("808080808080808040");
    auto const empty8    = std::string(8, '\0');
    auto const helmet    = hexToBytes("5e01010000010a000a00000000000000000000");
    auto const elytra    = hexToBytes("3e020100000108000a00000000000000000000");
    auto const boots     = hexToBytes("6101010000010c000a00000000000000000000");

    auto const snapArmor = ridPrefix + std::string(40, '\0');
    EXPECT_EQ(protocol::detectMobArmorEquipmentMode(snapArmor), protocol::ArmorWireMode::CerealOnly);

    auto const slotElytra = hexToBytes("780100003e020100000108000a00000000000000000000");
    auto const slotHelmet = hexToBytes("780000005e01010000010a000a00000000000000000000");
    auto const slotBoots  = hexToBytes("780300006101010000010c000a00000000000000000000");
    auto const content    = hexToBytes("7805") + helmet + elytra + empty8 + boots + empty8 + std::string(10, '\0');
    ASSERT_EQ(content.size(), 85u);

    fake::setRecordingInputs(ctx, {.protocolVersion = 975});
    stream.beginExternalSnapshot(0, {});
    ASSERT_TRUE(stream.injectGamePacket(ids::MobArmorEquipment, snapArmor));
    stream.endExternalSnapshot();
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, slotElytra));
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, slotHelmet));
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, slotBoots));
    ASSERT_TRUE(stream.injectGamePacket(kInventoryContent, content));
    stream.pumpOnGameThread();

    auto const armors = sentArmorPayloads(ctx);
    ASSERT_EQ(armors.size(), 5u);
    EXPECT_EQ(armors[0], snapArmor);
    EXPECT_EQ(armors[1], ridPrefix + empty8 + elytra + empty8 + empty8 + empty8);
    EXPECT_EQ(armors[2], ridPrefix + helmet + elytra + empty8 + empty8 + empty8);
    EXPECT_EQ(armors[3], ridPrefix + helmet + elytra + empty8 + boots + empty8);
    EXPECT_EQ(armors[4], ridPrefix + helmet + elytra + empty8 + boots + empty8);
}

TEST_F(PacketStreamerTest, ManualOnlyArmorInventoryRoundTripAndProtocolInference) {
    auto const ridPrefix = hexToBytes("808080808080808040");
    auto const empty1    = std::string(1, '\0');
    // zigzag(350)=700=0x02bc -> varint bc 05; count=1; aux=0; hasNetId=0; blockRid=0; extraLen=0.
    auto const manualHelmet = hexToBytes("bc05010000000000");
    // zigzag(574)=1148=0x047c -> varint fc 08; count=1; aux=0; hasNetId=1; zigzag(4)=08; blockRid=0; extraLen=2; 0102.
    auto const manualElytra = hexToBytes("fc08010000010800020102");

    auto const slotPacket = hexToBytes("78010000") + manualElytra;
    auto const contentPacket =
        hexToBytes("7805") + manualHelmet + manualElytra + empty1 + empty1 + empty1 + std::string(3, '\0');

    // ManualOnly inferred on protocolVersion 944 without a prior MobArmorEquipment packet.
    fake::setRecordingInputs(ctx, {.protocolVersion = 944});
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, slotPacket));
    ASSERT_TRUE(stream.injectGamePacket(kInventoryContent, contentPacket));
    stream.pumpOnGameThread();

    auto const armors = sentArmorPayloads(ctx);
    ASSERT_EQ(armors.size(), 2u);
    EXPECT_EQ(armors[0], ridPrefix + empty1 + manualElytra + empty1 + empty1 + empty1);
    EXPECT_EQ(armors[1], ridPrefix + manualHelmet + manualElytra + empty1 + empty1 + empty1);
}

TEST_F(PacketStreamerTest, ArmorSynthesisFailsClosedOnUnknownModeBadHeadersAndAfterReset) {
    auto const ridPrefix  = hexToBytes("808080808080808040");
    auto const empty8     = std::string(8, '\0');
    auto const elytra     = hexToBytes("3e020100000108000a00000000000000000000");
    auto const validSlot  = hexToBytes("78010000") + elytra;
    auto const badName    = hexToBytes("78010100") + elytra;
    auto const badStorage = hexToBytes("78010001") + elytra;
    auto const badCid     = hexToBytes("00010000") + elytra;
    auto const badTrailer = hexToBytes("7805") + elytra + empty8 + empty8 + empty8 + empty8 + std::string(9, '\0')
                          + std::string(1, '\x01');

    // Unknown mode on pv=975 emits no synthesized MobArmorEquipment.
    fake::setRecordingInputs(ctx, {.protocolVersion = 975});
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, validSlot));
    stream.pumpOnGameThread();
    EXPECT_TRUE(sentArmorPayloads(ctx).empty());

    // pv=2168 infers CerealOnly and rejects malformed headers/trailers/container ids.
    fake::setRecordingInputs(ctx, {.protocolVersion = 2168});
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, badName));
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, badStorage));
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, badCid));
    ASSERT_TRUE(stream.injectGamePacket(kInventoryContent, badTrailer));
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, validSlot));
    stream.pumpOnGameThread();

    auto armors = sentArmorPayloads(ctx);
    ASSERT_EQ(armors.size(), 1u);
    EXPECT_EQ(armors[0], ridPrefix + empty8 + elytra + empty8 + empty8 + empty8);

    // Reset clears cached armor mode so pv=975 fails closed again.
    stream.discardQueuedDispatches();
    fake::setRecordingInputs(ctx, {.protocolVersion = 975});
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, validSlot));
    stream.pumpOnGameThread();
    EXPECT_EQ(sentArmorPayloads(ctx).size(), 1u);
}

TEST_F(PacketStreamerTest, ClearAcceptedNativeEntitiesClearsArmorAndMismatched975ManualSeedRejectsCereal) {
    auto const ridPrefix   = hexToBytes("808080808080808040");
    auto const manualEmpty = ridPrefix + std::string(5, '\0');
    auto const cerealSlot  = hexToBytes("780100003e020100000108000a00000000000000000000");
    EXPECT_EQ(protocol::detectMobArmorEquipmentMode(manualEmpty), protocol::ArmorWireMode::ManualOnly);

    fake::setRecordingInputs(ctx, {.protocolVersion = 975});
    ASSERT_TRUE(stream.injectGamePacket(ids::MobArmorEquipment, manualEmpty));
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, cerealSlot));
    stream.pumpOnGameThread();
    ASSERT_EQ(sentArmorPayloads(ctx).size(), 1u);

    stream.clearAcceptedNativeEntities();
    ASSERT_TRUE(stream.injectGamePacket(kInventorySlot, cerealSlot));
    stream.pumpOnGameThread();
    EXPECT_EQ(sentArmorPayloads(ctx).size(), 1u);
}

TEST_F(PacketStreamerTest, HotbarObservationCommitsOnlyWhenAcceptedFreshAndSameWorld) {
    InterceptingPlatformHost host{ctx.host()};
    PacketStreamer           observed{host};
    observed.configureArchive({});

    // Outside dispatch or for non-PlayerEquipment packets, TLS observation is a no-op.
    PacketStreamer::observeEntityHotbarSlot(77, 1);
    EXPECT_FALSE(observed.hotbarSlotForRuntimeId(77));

    host.packets.onApply = [&](game::WorldGuard g, uint16_t id, std::string_view payload) {
        if (id == ids::SetTime) PacketStreamer::observeEntityHotbarSlot(77, 1);
        return host.packets.base.applyPacket(g, id, payload);
    };
    ASSERT_TRUE(observed.injectGamePacket(ids::SetTime, "tick"));
    observed.pumpOnGameThread();
    EXPECT_FALSE(observed.hotbarSlotForRuntimeId(77));

    // Invalid runtimeId or out-of-range slot is ignored even during PlayerEquipment.
    host.packets.onApply = [&](game::WorldGuard g, uint16_t id, std::string_view payload) {
        if (id == ids::PlayerEquipment) {
            PacketStreamer::observeEntityHotbarSlot(0, 2);
            PacketStreamer::observeEntityHotbarSlot(77, 9);
        }
        return host.packets.base.applyPacket(g, id, payload);
    };
    auto const invalidTicket = observed.injectGamePacket(ids::PlayerEquipment, "invalid");
    ASSERT_TRUE(invalidTicket);
    observed.pumpOnGameThread();
    EXPECT_EQ(observed.packetTicketState(*invalidTicket), Ticket::Completed);
    EXPECT_FALSE(observed.hotbarSlotForRuntimeId(0));
    EXPECT_FALSE(observed.hotbarSlotForRuntimeId(77));

    // Accepted, fresh, same-world dispatch commits both TLS entity slot and PlayerHotbar slot.
    host.packets.onApply = [&](game::WorldGuard g, uint16_t id, std::string_view payload) {
        if (id == ids::PlayerEquipment) PacketStreamer::observeEntityHotbarSlot(77, 2);
        return host.packets.base.applyPacket(g, id, payload);
    };
    auto const equipOk = observed.injectGamePacket(ids::PlayerEquipment, "equip");
    auto const barOk   = observed.injectGamePacket(kPlayerHotbar, hotbarPacket(3));
    ASSERT_TRUE(equipOk);
    ASSERT_TRUE(barOk);
    observed.pumpOnGameThread();
    EXPECT_EQ(observed.packetTicketState(*equipOk), Ticket::Completed);
    EXPECT_EQ(observed.packetTicketState(*barOk), Ticket::Completed);
    EXPECT_EQ(observed.hotbarSlotForRuntimeId(77), std::optional<uint8_t>{2});
    EXPECT_EQ(observed.recordedHotbarSlot(), std::optional<int>{3});

    // World generation change during applyPacket drops staged observations despite acceptance.
    host.packets.onApply = [&](game::WorldGuard g, uint16_t id, std::string_view payload) {
        if (id == ids::PlayerEquipment) PacketStreamer::observeEntityHotbarSlot(77, 5);
        observed.clearAcceptedNativeEntities();
        return host.packets.base.applyPacket(g, id, payload);
    };
    auto const equipWorldChange = observed.injectGamePacket(ids::PlayerEquipment, "world-change");
    ASSERT_TRUE(equipWorldChange);
    observed.pumpOnGameThread();
    EXPECT_EQ(observed.packetTicketState(*equipWorldChange), Ticket::Completed);
    EXPECT_FALSE(observed.hotbarSlotForRuntimeId(77));

    auto const barWorldChange = observed.injectGamePacket(kPlayerHotbar, hotbarPacket(6));
    ASSERT_TRUE(barWorldChange);
    observed.pumpOnGameThread();
    EXPECT_EQ(observed.packetTicketState(*barWorldChange), Ticket::Completed);
    EXPECT_FALSE(observed.recordedHotbarSlot());

    // Re-seed valid slots, then verify stream invalidation during applyPacket discards staged writes.
    host.packets.onApply = [&](game::WorldGuard g, uint16_t id, std::string_view payload) {
        if (id == ids::PlayerEquipment) PacketStreamer::observeEntityHotbarSlot(77, 2);
        return host.packets.base.applyPacket(g, id, payload);
    };
    ASSERT_TRUE(observed.injectGamePacket(ids::PlayerEquipment, "seed"));
    ASSERT_TRUE(observed.injectGamePacket(kPlayerHotbar, hotbarPacket(3)));
    observed.pumpOnGameThread();
    ASSERT_EQ(observed.hotbarSlotForRuntimeId(77), std::optional<uint8_t>{2});
    ASSERT_EQ(observed.recordedHotbarSlot(), std::optional<int>{3});

    host.packets.onApply = [&](game::WorldGuard g, uint16_t id, std::string_view payload) {
        if (id == ids::PlayerEquipment) PacketStreamer::observeEntityHotbarSlot(77, 6);
        observed.invalidateGeneration();
        return host.packets.base.applyPacket(g, id, payload);
    };
    auto const staleEquip = observed.injectGamePacket(ids::PlayerEquipment, "stale-equip");
    ASSERT_TRUE(staleEquip);
    observed.pumpOnGameThread();
    EXPECT_EQ(observed.packetTicketState(*staleEquip), Ticket::Stale);
    // invalidateGeneration() discards the staged write while preserving already-committed slots.
    EXPECT_EQ(observed.hotbarSlotForRuntimeId(77), std::optional<uint8_t>{2});

    auto const staleBar = observed.injectGamePacket(kPlayerHotbar, hotbarPacket(7));
    ASSERT_TRUE(staleBar);
    observed.pumpOnGameThread();
    EXPECT_EQ(observed.packetTicketState(*staleBar), Ticket::Stale);
    EXPECT_EQ(observed.recordedHotbarSlot(), std::optional<int>{3});

    // World/dimension reset clears committed hotbar slots.
    observed.clearAcceptedNativeEntities();
    EXPECT_EQ(observed.hotbarSlotForRuntimeId(77), std::nullopt);
    EXPECT_EQ(observed.recordedHotbarSlot(), std::nullopt);

    host.packets.onApply = [&](game::WorldGuard g, uint16_t id, std::string_view payload) {
        if (id == ids::PlayerEquipment) PacketStreamer::observeEntityHotbarSlot(77, 2);
        return host.packets.base.applyPacket(g, id, payload);
    };
    ASSERT_TRUE(observed.injectGamePacket(ids::PlayerEquipment, "reseed"));
    ASSERT_TRUE(observed.injectGamePacket(kPlayerHotbar, hotbarPacket(3)));
    observed.pumpOnGameThread();
    ASSERT_EQ(observed.hotbarSlotForRuntimeId(77), std::optional<uint8_t>{2});
    ASSERT_EQ(observed.recordedHotbarSlot(), std::optional<int>{3});
    observed.resetDimensionScopedState(0);
    EXPECT_EQ(observed.hotbarSlotForRuntimeId(77), std::nullopt);
    EXPECT_EQ(observed.recordedHotbarSlot(), std::nullopt);
}

TEST_F(PacketStreamerTest, HotbarObservationDiscardsStagedSlotOnRejectionFailureOrStaleGuard) {
    InterceptingPlatformHost host{ctx.host()};
    PacketStreamer           observed{host};
    observed.configureArchive({});

    host.packets.onApply = [&](game::WorldGuard g, uint16_t id, std::string_view payload) {
        if (id == ids::PlayerEquipment) PacketStreamer::observeEntityHotbarSlot(77, 2);
        return host.packets.base.applyPacket(g, id, payload);
    };
    ASSERT_TRUE(observed.injectGamePacket(ids::PlayerEquipment, "seed"));
    ASSERT_TRUE(observed.injectGamePacket(kPlayerHotbar, hotbarPacket(3)));
    observed.pumpOnGameThread();
    ASSERT_EQ(observed.hotbarSlotForRuntimeId(77), std::optional<uint8_t>{2});
    ASSERT_EQ(observed.recordedHotbarSlot(), std::optional<int>{3});

    // Explicit packet failure discards the staged TLS observation without overwriting slot 2.
    host.packets.onApply = [](game::WorldGuard, uint16_t id, std::string_view) {
        if (id == ids::PlayerEquipment) PacketStreamer::observeEntityHotbarSlot(77, 4);
        return game::makeError(game::ErrorCode::Failed, {}, "applyPacket", "failed");
    };
    auto const failedEquip = observed.injectGamePacket(ids::PlayerEquipment, "fail-equip");
    ASSERT_TRUE(failedEquip);
    observed.pumpOnGameThread();
    EXPECT_EQ(observed.packetTicketState(*failedEquip), Ticket::Rejected);
    EXPECT_EQ(observed.hotbarSlotForRuntimeId(77), std::optional<uint8_t>{2});

    // Explicit dispatch rejection discards PlayerHotbar without overwriting slot 3.
    host.packets.onApply = [](game::WorldGuard, uint16_t, std::string_view) {
        return game::makeError(game::ErrorCode::Rejected, {}, "applyPacket", "rejected");
    };
    auto const rejectedBar = observed.injectGamePacket(kPlayerHotbar, hotbarPacket(5));
    ASSERT_TRUE(rejectedBar);
    observed.pumpOnGameThread();
    EXPECT_EQ(observed.packetTicketState(*rejectedBar), Ticket::Rejected);
    EXPECT_EQ(observed.recordedHotbarSlot(), std::optional<int>{3});

    // Stale WorldGuard on direct pump discards staged observation when base.applyPacket rejects it.
    auto staleGuard = guard;
    --staleGuard.sessionId;
    host.packets.onApply = [&](game::WorldGuard g, uint16_t id, std::string_view payload) {
        if (id == ids::PlayerEquipment) PacketStreamer::observeEntityHotbarSlot(77, 6);
        return host.packets.base.applyPacket(g, id, payload);
    };
    auto const staleGuardEquip = observed.injectGamePacket(ids::PlayerEquipment, "stale-guard-equip");
    ASSERT_TRUE(staleGuardEquip);
    observed.pumpOnGameThread(staleGuard);
    EXPECT_EQ(observed.packetTicketState(*staleGuardEquip), Ticket::Rejected);
    EXPECT_EQ(observed.hotbarSlotForRuntimeId(77), std::optional<uint8_t>{2});

    // Stale WorldGuard on posted batch is rejected before applyPacket runs.
    int applyCalls = 0;
    host.packets.onApply = [&](game::WorldGuard g, uint16_t id, std::string_view payload) {
        ++applyCalls;
        return host.packets.base.applyPacket(g, id, payload);
    };
    auto const staleGuardBar = observed.injectGamePacket(kPlayerHotbar, hotbarPacket(8));
    ASSERT_TRUE(staleGuardBar);
    observed.dispatchInjectBatch(staleGuard);
    EXPECT_EQ(applyCalls, 0);
    EXPECT_EQ(observed.packetTicketState(*staleGuardBar), Ticket::Rejected);
    EXPECT_EQ(observed.recordedHotbarSlot(), std::optional<int>{3});

    // A staged observation from a rejected dispatch does not leak into the next accepted dispatch.
    bool shouldStage     = true;
    host.packets.onApply = [&](game::WorldGuard g, uint16_t id, std::string_view payload) -> game::Status {
        if (shouldStage) {
            PacketStreamer::observeEntityHotbarSlot(88, 6);
            return game::makeError(game::ErrorCode::Failed, {}, "applyPacket", "failed");
        }
        return host.packets.base.applyPacket(g, id, payload);
    };
    auto const rejectedStage = observed.injectGamePacket(ids::PlayerEquipment, "reject-stage");
    ASSERT_TRUE(rejectedStage);
    observed.pumpOnGameThread();
    EXPECT_EQ(observed.packetTicketState(*rejectedStage), Ticket::Rejected);

    shouldStage = false;
    auto const cleanFollowUp = observed.injectGamePacket(ids::PlayerEquipment, "clean-followup");
    ASSERT_TRUE(cleanFollowUp);
    observed.pumpOnGameThread();
    EXPECT_EQ(observed.packetTicketState(*cleanFollowUp), Ticket::Completed);
    EXPECT_FALSE(observed.hotbarSlotForRuntimeId(88));
    EXPECT_EQ(observed.hotbarSlotForRuntimeId(77), std::optional<uint8_t>{2});
    EXPECT_EQ(observed.recordedHotbarSlot(), std::optional<int>{3});
}

namespace {

std::string buildSetActorDataFlagsPayload(
    uint64_t                runtimeId,
    std::optional<uint64_t> lowFlags,
    std::optional<uint64_t> highFlags,
    bool                    duplicateDataItemType
) {
    auto const appendVarUInt = [](std::string& out, uint64_t value) {
        while (value >= 0x80) {
            out.push_back(static_cast<char>((value & 0x7f) | 0x80));
            value >>= 7;
        }
        out.push_back(static_cast<char>(value));
    };
    std::string meta;
    uint64_t const count = (lowFlags ? 1u : 0u) + (highFlags ? 1u : 0u);
    appendVarUInt(meta, count);
    auto const appendLong = [&](uint32_t key, uint64_t bits) {
        appendVarUInt(meta, key);
        appendVarUInt(meta, 7); // ItemType::Long
        if (duplicateDataItemType) appendVarUInt(meta, 7);
        appendVarUInt(meta, (bits << 1) ^ (uint64_t{0} - (bits >> 63)));
    };
    if (lowFlags) appendLong(protocol::kActorDataKeyFlags, *lowFlags);
    if (highFlags) appendLong(protocol::kActorDataKeyFlags2, *highFlags);
    return protocol::buildPlayerNametagSetActorData(runtimeId, meta);
}

std::string encodeRemoveActorPayload(int64_t uniqueId) {
    format::ByteBuffer buf;
    buf.writeVarInt64(uniqueId);
    return std::string(buf.view());
}

ReplayPlayerInfo const* findPlayerByRecorder(std::vector<ReplayPlayerInfo> const& players, bool recorder) {
    for (auto const& player : players) {
        if (player.recorder == recorder) return &player;
    }
    return nullptr;
}

} // namespace

TEST(ReplayArchiveDispatchStatusFlagsTest, DecodesPlayerFlagsForRecorderAndRemoteAndResetsOnSeekRemoveAndClose) {
    constexpr uint64_t kLowOnFire    = uint64_t{1} << protocol::kActorFlagOnFire;
    constexpr uint64_t kLowSneaking  = uint64_t{1} << protocol::kActorFlagSneaking;
    constexpr uint64_t kLowUsingItem = protocol::kActorFlagUsingItemMask;
    constexpr uint64_t kHighBlocking = uint64_t{1} << (protocol::kActorFlagBlocking - 64);
    constexpr uint64_t kHighTransBlk = uint64_t{1} << (protocol::kActorFlagTransitionBlocking - 64);
    constexpr uint64_t kHighSleeping = uint64_t{1} << (protocol::kActorFlagSleeping - 64);

    struct LayoutCase {
        char const* gameVersion;
        int         protocolVersion;
        bool        duplicateDataItemType;
    };
    LayoutCase const cases[] = {
        {"1.26.50", 2193, false},
        {"1.26.60", 2225, true },
    };

    for (auto const& tc : cases) {
        SCOPED_TRACE(tc.gameVersion);
        format::PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(format::PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});

        protocol::MinimalAddPlayerSpec local{};
        local.uuid[0]   = 1;
        local.name      = "Recorder";
        local.runtimeId = protocol::kRecordedPlayerRuntimeId;
        local.uniqueId  = protocol::kRecordedPlayerUniqueId;

        protocol::MinimalAddPlayerSpec remote{};
        remote.uuid[0]   = 2;
        remote.name      = "RemotePlayer";
        remote.runtimeId = 5001;
        remote.uniqueId  = 2001;

        format::ByteBuffer list;
        list.writeByte(0);
        list.writeUnsignedVarInt(1);
        list.write(remote.uuid.data(), remote.uuid.size());
        list.writeVarInt64(remote.uniqueId);
        list.writeString(remote.name);
        writer.writeGamePacket(ids::PlayerList, list.view());
        writer.writeCreateLocalPlayer(protocol::encodeMinimalAddPlayer(local));
        writer.writeGamePacket(ids::AddPlayer, protocol::encodeMinimalAddPlayer(remote));

        // Snapshot: recorder is on fire + sneaking + sleeping; remote is using item + transition-blocking.
        writer.writeGamePacket(
            ids::SetActorData,
            buildSetActorDataFlagsPayload(
                protocol::kRecordedPlayerRuntimeId,
                kLowOnFire | kLowSneaking,
                kHighSleeping,
                tc.duplicateDataItemType
            )
        );
        writer.writeGamePacket(
            ids::SetActorData,
            buildSetActorDataFlagsPayload(
                remote.runtimeId,
                kLowUsingItem,
                kHighTransBlk,
                tc.duplicateDataItemType
            )
        );
        // Mismatched layout must be ignored without corrupting existing flags.
        writer.writeGamePacket(
            ids::SetActorData,
            buildSetActorDataFlagsPayload(
                remote.runtimeId,
                kLowOnFire | kLowSneaking,
                kHighSleeping,
                !tc.duplicateDataItemType
            )
        );
        writer.endSnapshot();

        // Tick 1: partial updates preserve untouched words.
        writer.writeGamePacket(
            ids::SetActorData,
            buildSetActorDataFlagsPayload(
                protocol::kRecordedPlayerRuntimeId,
                kLowUsingItem,
                std::nullopt,
                tc.duplicateDataItemType
            )
        );
        writer.writeGamePacket(
            ids::SetActorData,
            buildSetActorDataFlagsPayload(
                remote.runtimeId,
                std::nullopt,
                kHighBlocking | kHighSleeping,
                tc.duplicateDataItemType
            )
        );
        writer.writeNextTick();

        // Tick 2: clear recorder flags, remove remote, then re-spawn remote with same runtimeId.
        writer.writeGamePacket(
            ids::SetActorData,
            buildSetActorDataFlagsPayload(
                protocol::kRecordedPlayerRuntimeId,
                uint64_t{0},
                uint64_t{0},
                tc.duplicateDataItemType
            )
        );
        writer.writeGamePacket(ids::RemoveActor, encodeRemoveActorPayload(remote.uniqueId));
        writer.writeGamePacket(ids::AddPlayer, protocol::encodeMinimalAddPlayer(remote));
        writer.writeNextTick();

        format::PlaybackMeta meta;
        meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
        meta.replayUuid      = "status-flags";
        meta.name            = "StatusFlags";
        meta.worldName       = "TestWorld";
        meta.totalTicks      = 2;
        meta.gameVersion     = tc.gameVersion;
        meta.protocolVersion = tc.protocolVersion;
        meta.chunks.insert("chunk_0.bin", format::PlaybackChunkMeta{2, false});

        playback::testing::ScopedTempDir dir;
        auto const                         path     = dir.child("status_flags.playback");
        auto const                         metadata = meta.toJson();
        auto const                         chunk    = writer.popBuffer();
        std::string                        error;
        ASSERT_TRUE(
            io::writeArchive(
                path,
                {
                    {"metadata.json", {metadata.begin(), metadata.end()}},
                    {"chunk_0.bin",   {chunk.begin(), chunk.end()}      },
                },
                error
            )
        ) << error;

        playback::testing::ReplayTestContext world;
        WorldDriver                          driver(world.ctx);
        ASSERT_TRUE(driver.onArchiveOpened({.filePath = path}));
        ASSERT_TRUE(driver.enterReplayWorld({}));
        playback::testing::makeReadyReplayWorld(driver);

        ReplayArchiveDispatch dispatch;
        ASSERT_TRUE(dispatch.open(path, tc.gameVersion, tc.protocolVersion, &error)) << error;
        ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &error)) << error;

        {
            auto const players = dispatch.replayPlayers();
            ASSERT_EQ(players.size(), 2u);
            auto const* rec = findPlayerByRecorder(players, true);
            auto const* rem = findPlayerByRecorder(players, false);
            ASSERT_NE(rec, nullptr);
            ASSERT_NE(rem, nullptr);
            EXPECT_TRUE(rec->onFire);
            EXPECT_TRUE(rec->sneaking);
            EXPECT_FALSE(rec->usingItem);
            EXPECT_FALSE(rec->blocking);
            EXPECT_TRUE(rec->sleeping);

            EXPECT_FALSE(rem->onFire);
            EXPECT_FALSE(rem->sneaking);
            EXPECT_TRUE(rem->usingItem);
            EXPECT_TRUE(rem->blocking);
            EXPECT_FALSE(rem->sleeping);
        }

        // Step tick 1: partial low/high word merges keep opposite words intact.
        ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &error)) << error;
        {
            auto const players = dispatch.replayPlayers();
            ASSERT_EQ(players.size(), 2u);
            auto const* rec = findPlayerByRecorder(players, true);
            auto const* rem = findPlayerByRecorder(players, false);
            ASSERT_NE(rec, nullptr);
            ASSERT_NE(rem, nullptr);
            EXPECT_FALSE(rec->onFire);
            EXPECT_FALSE(rec->sneaking);
            EXPECT_TRUE(rec->usingItem);
            EXPECT_FALSE(rec->blocking);
            EXPECT_TRUE(rec->sleeping);

            EXPECT_FALSE(rem->onFire);
            EXPECT_FALSE(rem->sneaking);
            EXPECT_TRUE(rem->usingItem);
            EXPECT_TRUE(rem->blocking);
            EXPECT_TRUE(rem->sleeping);
        }

        // Step tick 2: recorder cleared; remote removed and re-spawned with same runtimeId starts clean.
        ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &error)) << error;
        {
            auto const players = dispatch.replayPlayers();
            ASSERT_EQ(players.size(), 2u);
            auto const* rec = findPlayerByRecorder(players, true);
            auto const* rem = findPlayerByRecorder(players, false);
            ASSERT_NE(rec, nullptr);
            ASSERT_NE(rem, nullptr);
            EXPECT_FALSE(rec->onFire);
            EXPECT_FALSE(rec->sneaking);
            EXPECT_FALSE(rec->usingItem);
            EXPECT_FALSE(rec->blocking);
            EXPECT_FALSE(rec->sleeping);

            EXPECT_FALSE(rem->onFire);
            EXPECT_FALSE(rem->sneaking);
            EXPECT_FALSE(rem->usingItem);
            EXPECT_FALSE(rem->blocking);
            EXPECT_FALSE(rem->sleeping);
        }

        // Backward seek to tick 0 reloads snapshot and restores tick-0 flags with no stale state.
        ASSERT_TRUE(dispatch.seekToTick(0, driver, &error)) << error;
        {
            auto const players = dispatch.replayPlayers();
            ASSERT_EQ(players.size(), 2u);
            auto const* rec = findPlayerByRecorder(players, true);
            auto const* rem = findPlayerByRecorder(players, false);
            ASSERT_NE(rec, nullptr);
            ASSERT_NE(rem, nullptr);
            EXPECT_TRUE(rec->onFire);
            EXPECT_TRUE(rec->sneaking);
            EXPECT_FALSE(rec->usingItem);
            EXPECT_FALSE(rec->blocking);
            EXPECT_TRUE(rec->sleeping);

            EXPECT_FALSE(rem->onFire);
            EXPECT_FALSE(rem->sneaking);
            EXPECT_TRUE(rem->usingItem);
            EXPECT_TRUE(rem->blocking);
            EXPECT_FALSE(rem->sleeping);
        }

        // In-place forward seek to tick 1 applies tick-1 deltas cleanly.
        ASSERT_TRUE(dispatch.seekToTick(1, driver, &error)) << error;
        {
            auto const players = dispatch.replayPlayers();
            ASSERT_EQ(players.size(), 2u);
            auto const* rec = findPlayerByRecorder(players, true);
            auto const* rem = findPlayerByRecorder(players, false);
            ASSERT_NE(rec, nullptr);
            ASSERT_NE(rem, nullptr);
            EXPECT_FALSE(rec->onFire);
            EXPECT_FALSE(rec->sneaking);
            EXPECT_TRUE(rec->usingItem);
            EXPECT_FALSE(rec->blocking);
            EXPECT_TRUE(rec->sleeping);

            EXPECT_FALSE(rem->onFire);
            EXPECT_FALSE(rem->sneaking);
            EXPECT_TRUE(rem->usingItem);
            EXPECT_TRUE(rem->blocking);
            EXPECT_TRUE(rem->sleeping);
        }

        dispatch.close();
        EXPECT_TRUE(dispatch.replayPlayers().empty());
    }
}

TEST(ItemStackResponseClearTest, ParsesReal2225HexPayloadsAndEncodesEmptyInventorySlots) {
    // Exact ItemStackResponse (148) payloads recorded from 2026-12-29T19-39-19.playback (protocol 2225).
    std::pair<std::string_view, uint8_t> const kCases[] = {
        {"01001101020c000100000000000000070001000001015a000000", 0}, // t=117 hotbar 0 -> chest 0
        {"01001501020c000101010000000000070001010101015c000000", 1}, // t=125 hotbar 1 -> chest 1
        {"01001901020c000102020000000000070001020201015e000000", 2}, // t=133 hotbar 2 -> chest 2
    };
    for (auto const& [hex, expectedSlot] : kCases) {
        auto const clears = protocol::parseItemStackResponseClears(hexToBytes(hex), 2225);
        ASSERT_EQ(clears.size(), 1u);
        EXPECT_EQ(clears[0], expectedSlot);

        auto const clearPkt = protocol::encodeEmptyInventorySlotPacket(0, clears[0], 2225);
        EXPECT_EQ(clearPkt.packetId, 50u);
        auto const expected = std::string{'\x00', static_cast<char>(expectedSlot)} + std::string(10, '\0');
        EXPECT_EQ(clearPkt.payload, expected);
    }
}

TEST(ItemStackResponseClearTest, HandlesContainerMappingsDynamicIdsAndLegacyProtocols) {
    // 2225: Hotbar(28) accepts 0..8, Inventory(29) accepts 9..35, Combined(12) deduplicates, dynamic ignored.
    auto const mixed2225 = hexToBytes(
        "0100110104"
        "1c0002" "00000000000000" "09090000000000"
        "1d0002" "00000000000000" "09090000000000"
        "0c0002" "00000000000000" "23230000000000"
        "1c010100000001" "01010000000000"
    );
    auto const clears2225 = protocol::parseItemStackResponseClears(mixed2225, 2225);
    ASSERT_EQ(clears2225.size(), 3u);
    EXPECT_EQ(clears2225[0], 0u);
    EXPECT_EQ(clears2225[1], 9u);
    EXPECT_EQ(clears2225[2], 35u);

    // 2168 (cereal, mandatory u32 LE dynamicId): dynamicId==0 maps Hotbar(31), nonzero is ignored.
    auto const static2168  = hexToBytes("01001101011f000000000103030000000000");
    auto const dynamic2168 = hexToBytes("01001101011f070000000103030000000000");
    auto const clears2168  = protocol::parseItemStackResponseClears(static2168, 2168);
    ASSERT_EQ(clears2168.size(), 1u);
    EXPECT_EQ(clears2168[0], 3u);
    EXPECT_TRUE(protocol::parseItemStackResponseClears(dynamic2168, 2168).empty());

    // 944 (manual): no containers optional byte; Hotbar(31), Inventory(32); empty descriptor is 1 zero byte.
    auto const manual944 = hexToBytes(
        "01001102"
        "1f0001" "00000000000000"
        "200001" "09090000000000"
    );
    auto const clears944 = protocol::parseItemStackResponseClears(manual944, 944);
    ASSERT_EQ(clears944.size(), 2u);
    EXPECT_EQ(clears944[0], 0u);
    EXPECT_EQ(clears944[1], 9u);
    auto const clear944 = protocol::encodeEmptyInventorySlotPacket(0, 0, 944);
    EXPECT_EQ(clear944.packetId, 50u);
    EXPECT_EQ(clear944.payload, std::string(5, '\0'));
}

TEST(ItemStackResponseClearTest, FailsClosedOnNonOkAndMalformedPayloads) {
    auto const valid = hexToBytes("01001101020c000100000000000000070001000001015a000000");
    EXPECT_TRUE(protocol::parseItemStackResponseClears({}, 2225).empty());
    EXPECT_TRUE(protocol::parseItemStackResponseClears(valid.substr(0, valid.size() - 1), 2225).empty());
    EXPECT_TRUE(protocol::parseItemStackResponseClears(valid + '\0', 2225).empty());
    EXPECT_TRUE(protocol::parseItemStackResponseClears(hexToBytes("01011100"), 2225).empty()); // non-OK
    EXPECT_TRUE(protocol::parseItemStackResponseClears(hexToBytes("0101110100"), 2225).empty()); // non-OK + containers
    EXPECT_TRUE(protocol::parseItemStackResponseClears(hexToBytes("0100110200"), 2225).empty()); // bad bool
    EXPECT_TRUE(
        protocol::parseItemStackResponseClears(hexToBytes("01001101010c00010000000102000000"), 2225).empty()
    ); // amount==0 with hasNetId==1
    EXPECT_TRUE(protocol::parseItemStackResponseClears(valid, 0).empty());
    EXPECT_TRUE(protocol::parseItemStackResponseClears(valid, 700).empty());
    EXPECT_TRUE(protocol::encodeEmptyInventorySlotPacket(256, 0, 2225).payload.empty());
    EXPECT_TRUE(protocol::encodeEmptyInventorySlotPacket(0, 0, 0).payload.empty());
}

TEST(ItemStackResponseClearTest, ReplayArchiveDispatchSynthesizesEmptyInventorySlotClears) {
    format::PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(format::PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});
    writer.endSnapshot();
    writer.writeGamePacket(148, hexToBytes("01001101020c000100000000000000070001000001015a000000"));
    writer.writeNextTick();
    writer.writeGamePacket(148, hexToBytes("01001501020c000101010000000000070001010101015c000000"));
    writer.writeNextTick();
    writer.writeGamePacket(148, hexToBytes("01001901020c000102020000000000070001020201015e000000"));
    writer.writeNextTick();

    format::PlaybackMeta meta;
    meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "isr-clear";
    meta.name            = "IsrClear";
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 3;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 2225;
    meta.chunks.insert("chunk_0.bin", format::PlaybackChunkMeta{3, false});

    playback::testing::ScopedTempDir dir;
    auto const                         path     = dir.child("isr_clear.playback");
    auto const                         metadata = meta.toJson();
    auto const                         chunk    = writer.popBuffer();
    std::string                        error;
    ASSERT_TRUE(
        io::writeArchive(
            path,
            {
                {"metadata.json", {metadata.begin(), metadata.end()}},
                {"chunk_0.bin",   {chunk.begin(), chunk.end()}      },
            },
            error
        )
    ) << error;

    playback::testing::ReplayTestContext world;
    WorldDriver                          driver(world.ctx);
    ASSERT_TRUE(driver.onArchiveOpened({.filePath = path}));
    ASSERT_TRUE(driver.enterReplayWorld({}));
    playback::testing::makeReadyReplayWorld(driver);

    ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(path, "1.26.60", 2225, &error)) << error;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &error)) << error;
    fake::clearTrace(world.ctx);

    ASSERT_TRUE(dispatch.stepTicks(3, driver, false, &error)) << error;
    driver.streamer().pumpOnGameThread();

    std::vector<std::string> clears;
    for (auto const& pkt : fake::traceSentPackets(world.ctx)) {
        if (pkt.packetId == kInventorySlot) clears.push_back(pkt.payload);
    }
    ASSERT_EQ(clears.size(), 3u);
    for (uint8_t slot = 0; slot < 3; ++slot) {
        auto const expected = std::string{'\x00', static_cast<char>(slot)} + std::string(10, '\0');
        EXPECT_EQ(clears[slot], expected);
    }
}

TEST(ItemStackResponseClearTest, PacketLifecycleIsolatesNativeContainerAndInventoryPackets) {
    constexpr uint16_t kReplaced[] = {17, 31, 32, 46, 48, 49, 50, 56, 310};
    protocol::ReplayPacketIsolationContext dropNative{
        .replayActive = true, .worldJoined = true, .dropLocalServerWorldPackets = true
    };
    protocol::ReplayPacketIsolationContext injected = dropNative;
    injected.injected                               = true;

    for (uint16_t id : kReplaced) {
        EXPECT_TRUE(protocol::isNativeServerPacketReplacedByReplay(id));
        EXPECT_EQ(protocol::decideReplayPacketIsolation(dropNative, id), protocol::ReplayPacketIsolation::Drop);
        EXPECT_EQ(protocol::decideReplayPacketIsolation(injected, id), protocol::ReplayPacketIsolation::Forward);
    }

    constexpr auto kClose = protocol::PacketIds::ContainerClose;
    EXPECT_TRUE(protocol::isNativeServerPacketReplacedByReplay(kClose));
    EXPECT_EQ(protocol::decideReplayPacketIsolation(injected, kClose), protocol::ReplayPacketIsolation::Forward);
    for (bool serverInitiated : {true, false}) {
        auto const close = protocol::parseContainerCloseHeader(protocol::encodeContainerClose(1, 0, serverInitiated));
        ASSERT_TRUE(close.has_value());
        dropNative.containerCloseIsAck = !close->serverInitiatedClose;
        EXPECT_EQ(
            protocol::decideReplayPacketIsolation(dropNative, kClose),
            serverInitiated ? protocol::ReplayPacketIsolation::Drop : protocol::ReplayPacketIsolation::Forward
        );
    }
}

} // namespace
} // namespace playback::core::replay
