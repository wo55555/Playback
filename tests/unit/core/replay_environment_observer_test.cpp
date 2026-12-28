#include "playback/core/replay/ReplayEnvironmentObserver.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/ObserverSync.h"
#include "playback/core/replay/SimulationModePolicy.h"

#include <atomic>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using playback::core::format::ByteBuffer;
namespace PacketIds = playback::core::protocol::PacketIds;

std::string setTimePayload(std::int32_t ticks) {
    ByteBuffer buf;
    buf.writeVarInt(ticks);
    return std::string(buf.view());
}

std::string levelEventPayload(std::int32_t eventId, std::int32_t data) {
    ByteBuffer buf;
    buf.writeVarInt(eventId);
    buf.writeFloat(1.0f);
    buf.writeFloat(2.0f);
    buf.writeFloat(3.0f);
    buf.writeVarInt(data);
    return std::string(buf.view());
}

protocol::GameRuleEntry boolRule(std::string name, bool value) {
    protocol::GameRuleEntry rule;
    rule.name      = std::move(name);
    rule.editable  = true;
    rule.type      = protocol::GameRuleType::Bool;
    rule.boolValue = value;
    return rule;
}

protocol::GameRuleEntry intRule(std::string name, std::uint32_t bits) {
    protocol::GameRuleEntry rule;
    rule.name    = std::move(name);
    rule.type    = protocol::GameRuleType::Int;
    rule.intBits = bits;
    return rule;
}

TEST(SimulationModePolicyTest, RejectsInvalidScalesAndGrantsBeforeCheckingBusy) {
    game::SimulationMode previous{};
    previous.gateClientTicks = true;
    previous.grantTick = 7u;
    game::SimulationMode requested{};
    for (float scale : {0.f, -1.f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        requested.timeScale = scale;
        EXPECT_EQ(planSimulationModeTransition(previous, requested, {}, {}).decision, SimulationModeDecision::Invalid);
    }
    requested.timeScale = 1.f;
    requested.grantTick = 0u;
    EXPECT_EQ(planSimulationModeTransition(previous, requested, {}, {}).decision, SimulationModeDecision::Invalid);
    requested.gateClientTicks = true;
    EXPECT_EQ(planSimulationModeTransition(previous, requested, {}, {}, false).decision, SimulationModeDecision::Invalid);
    EXPECT_EQ(planSimulationModeTransition(previous, requested, {}, {}).decision, SimulationModeDecision::Busy);
    auto const accepted = planSimulationModeTransition({}, requested, {}, {});
    EXPECT_EQ(accepted.decision, SimulationModeDecision::Accept);
    EXPECT_TRUE(accepted.nextMode.grantTick == 0u);
}

TEST(SimulationModePolicyTest, SuppressesRepeatedGrantsAndTracksPauseChangesIndependently) {
    game::SimulationMode previous{};
    previous.isolated = previous.joined = previous.gateClientTicks = true;
    auto requested = previous;
    requested.paused = true;
    requested.grantTick = 7u;
    auto plan = planSimulationModeTransition(previous, requested, 7u, 6u);
    EXPECT_EQ(plan.decision, SimulationModeDecision::Accept);
    EXPECT_FALSE(plan.startingSession);
    EXPECT_TRUE(plan.simPausedChanged);
    EXPECT_FALSE(plan.levelPausedChanged);
    EXPECT_FALSE(plan.nextMode.grantTick.has_value());
    EXPECT_TRUE(plan.nextClaimedGrant == 7u);
    EXPECT_TRUE(plan.nextConsumedGrant == 6u);

    previous = requested;
    requested.levelPaused = true;
    plan = planSimulationModeTransition(previous, requested, {}, 7u);
    EXPECT_EQ(plan.decision, SimulationModeDecision::Accept);
    EXPECT_FALSE(plan.simPausedChanged);
    EXPECT_TRUE(plan.levelPausedChanged);
    EXPECT_FALSE(plan.nextMode.grantTick.has_value());
    plan = planSimulationModeTransition(previous, requested, 5u, 6u, false);
    EXPECT_TRUE(plan.nextMode.grantTick == 7u);

    requested.grantTick.reset();
    requested.gateClientTicks = false;
    plan = planSimulationModeTransition(previous, requested, 7u, 6u);
    EXPECT_EQ(plan.decision, SimulationModeDecision::Accept);
    EXPECT_FALSE(plan.nextClaimedGrant.has_value());
    EXPECT_FALSE(plan.nextConsumedGrant.has_value());
}

TEST(SimulationModePolicyTest, StartingSessionClearsGrantHistoryBeforeDeduplication) {
    game::SimulationMode requested{};
    requested.isolated = requested.joined = requested.gateClientTicks = true;
    requested.grantTick = 8u;
    for (bool isolated : {false, true}) {
        game::SimulationMode previous{};
        previous.isolated = isolated;
        previous.joined = !isolated;
        auto const plan = planSimulationModeTransition(previous, requested, 8u, 7u);
        EXPECT_TRUE(plan.startingSession);
        EXPECT_FALSE(plan.nextClaimedGrant.has_value());
        EXPECT_FALSE(plan.nextConsumedGrant.has_value());
        EXPECT_TRUE(plan.nextMode.grantTick == 8u);
        EXPECT_FALSE(planSimulationModeTransition({}, previous, {}, {}).startingSession);
    }
}

TEST(ServerSubTickAllowanceTest, RepeatedRequestsTakeMaximumAndResetDropsRemainder) {
    ServerSubTickAllowance allowance;
    EXPECT_FALSE(allowance.tryConsume());
    allowance.allowAtLeast(2);
    allowance.allowAtLeast(2);
    allowance.allowAtLeast(1);
    EXPECT_EQ(allowance.load(), 2u);
    EXPECT_TRUE(allowance.tryConsume());
    EXPECT_TRUE(allowance.tryConsume());
    EXPECT_FALSE(allowance.tryConsume());
    allowance.allowAtLeast(2);
    allowance.reset();
    EXPECT_EQ(allowance.load(), 0u);
    EXPECT_FALSE(allowance.tryConsume());
}

TEST(ServerSubTickAllowanceTest, ConcurrentConsumersShareOneBudget) {
    ServerSubTickAllowance allowance;
    allowance.allowAtLeast(4096);
    std::atomic<unsigned> consumed{};
    std::atomic<bool> start{};
    std::vector<std::thread> workers;
    for (int i = 0; i < 8; ++i) {
        workers.emplace_back([&] {
            while (!start.load()) std::this_thread::yield();
            while (allowance.tryConsume()) ++consumed;
        });
    }
    start.store(true);
    for (auto& worker : workers) worker.join();
    EXPECT_EQ(consumed.load(), 4096u);
    EXPECT_EQ(allowance.load(), 0u);
}

TEST(ServerSubTickAllowanceTest, ObserverTeleportGuaranteesMinimumPulseWithoutAccumulating) {
    EXPECT_EQ(kReplayObserverPulseTicks, 2u);
    ServerSubTickAllowance allowance;
    allowance.allowObserverTeleport();
    EXPECT_EQ(allowance.load(), kReplayObserverPulseTicks);
    allowance.allowObserverTeleport();
    EXPECT_EQ(allowance.load(), kReplayObserverPulseTicks);

    EXPECT_TRUE(allowance.tryConsume());
    EXPECT_EQ(allowance.load(), 1u);
    allowance.allowObserverTeleport();
    EXPECT_EQ(allowance.load(), kReplayObserverPulseTicks);

    allowance.allowAtLeast(5);
    allowance.allowObserverTeleport();
    EXPECT_EQ(allowance.load(), 5u);
}

TEST(ObserverSyncTest, ServerColumnChangesOnlyForGuardColumnParkOrRetry) {
    ServerObserverColumn const column{-1, 2};
    EXPECT_TRUE(column.needsSync({}, true, false, false));
    EXPECT_FALSE(column.needsSync(column, true, false, false));
    EXPECT_TRUE(column.needsSync(column, false, false, false));
    EXPECT_TRUE(column.needsSync(column, true, true, false));
    EXPECT_TRUE(column.needsSync(column, true, false, true));
    EXPECT_TRUE(column.needsSync(ServerObserverColumn{0, 2}, true, false, false));
    EXPECT_TRUE(column.needsSync(ServerObserverColumn{-1, 1}, true, false, false));
}

TEST(ObserverSyncTest, RotationAloneTriggersBeyondThresholdAcrossYawWrap) {
    ObserverSync sync;
    ObserverPose pose{};
    pose.valid = true;
    pose.yaw = -180.f;
    auto const initial = sync.planSync(pose, 1, 0);
    ASSERT_TRUE(initial.has_value());
    ASSERT_TRUE(sync.complete(initial->generation, true));
    EXPECT_FALSE(sync.planSync(pose, 1, 0).has_value());
    pose.yaw = 180.f;
    EXPECT_FALSE(sync.planSync(pose, 1, 0).has_value());
    pose.yaw = 179.75f;
    EXPECT_FALSE(sync.planSync(pose, 1, 0).has_value());
    pose.yaw = 179.5f;
    auto const turn = sync.planSync(pose, 1, 0);
    ASSERT_TRUE(turn.has_value());
    EXPECT_FALSE(turn->forced);
    ASSERT_TRUE(sync.complete(turn->generation, true));
    pose.pitch = -0.25f;
    EXPECT_FALSE(sync.planSync(pose, 1, 0).has_value());
    pose.pitch = -0.5f;
    auto const tilt = sync.planSync(pose, 1, 0);
    ASSERT_TRUE(tilt.has_value());
    EXPECT_FALSE(tilt->forced);
    ASSERT_TRUE(sync.complete(tilt->generation, true));
    EXPECT_FALSE(sync.planSync(pose, 1, 0).has_value());
    pose.pitch = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(sync.planSync(pose, 1, 0).has_value());
    pose.pitch = 0.f;
    pose.yaw = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(sync.planSync(pose, 1, 0).has_value());
}

TEST(ReplayEnvironmentObserverTest, SetTimeUpdatesRecordedTime) {
    ReplayEnvironmentState    state;
    ReplayEnvironmentObserver observer(state);
    std::string const         payload = setTimePayload(13000);

    ObserveResult const result = observer.observe(PacketIds::SetTime, payload);
    EXPECT_FALSE(result.consumed);
    EXPECT_FALSE(result.rewritten.has_value());
    ASSERT_TRUE(state.recordedTime().has_value());
    EXPECT_EQ(*state.recordedTime(), 13000);
}

TEST(ReplayEnvironmentObserverTest, MalformedSetTimeIsIgnored) {
    ReplayEnvironmentState    state;
    ReplayEnvironmentObserver observer(state);
    state.setRecordedTime(10);

    ObserveResult const result = observer.observe(PacketIds::SetTime, std::string_view{"\x80", 1});
    EXPECT_FALSE(result.consumed);
    EXPECT_FALSE(result.rewritten.has_value());
    ASSERT_TRUE(state.recordedTime().has_value());
    EXPECT_EQ(*state.recordedTime(), 10);
}

TEST(ReplayEnvironmentObserverTest, RainAndThunderStartAndStop) {
    ReplayEnvironmentState    state;
    ReplayEnvironmentObserver observer(state);

    ObserveResult const rain = observer.observe(PacketIds::LevelEvent, levelEventPayload(3001, 65535));
    EXPECT_FALSE(rain.consumed);
    EXPECT_NEAR(state.recordedRain(), 1.0f, 1e-4f);

    ObserveResult const thunder = observer.observe(PacketIds::LevelEvent, levelEventPayload(3002, 32768));
    EXPECT_FALSE(thunder.consumed);
    EXPECT_NEAR(state.recordedLightning(), 32768.0f / 65535.0f, 1e-4f);

    EXPECT_FALSE(observer.observe(PacketIds::LevelEvent, levelEventPayload(3003, 1)).consumed);
    EXPECT_EQ(state.recordedRain(), 0.0f);
    EXPECT_FALSE(observer.observe(PacketIds::LevelEvent, levelEventPayload(3004, 1)).consumed);
    EXPECT_EQ(state.recordedLightning(), 0.0f);
}

TEST(ReplayEnvironmentObserverTest, UnrelatedLevelEventForwardsUnchanged) {
    ReplayEnvironmentState    state;
    ReplayEnvironmentObserver observer(state);
    state.noteStartRaining(1000);
    std::string const payload = levelEventPayload(2000, 9);

    ObserveResult const result = observer.observe(PacketIds::LevelEvent, payload);
    EXPECT_FALSE(result.consumed);
    EXPECT_FALSE(result.rewritten.has_value());
    EXPECT_NEAR(state.recordedRain(), 1000.0f / 65535.0f, 1e-4f);
}

TEST(ReplayEnvironmentObserverTest, FiltersCycleRulesAndKeepsOthers) {
    ReplayEnvironmentState               state;
    ReplayEnvironmentObserver            observer(state);
    std::vector<protocol::GameRuleEntry> rules{
        boolRule("doDaylightCycle", false),
        intRule("randomtickspeed", 3u),
        boolRule("DOWEATHERCYCLE", true),
    };

    ObserveResult const result = observer.observe(PacketIds::GameRulesChanged, protocol::encodeGameRulesChanged(rules));
    EXPECT_FALSE(result.consumed);
    ASSERT_TRUE(result.rewritten.has_value());
    EXPECT_FALSE(state.doDaylightCycle());
    EXPECT_TRUE(state.doWeatherCycle());

    auto const rewritten = protocol::parseGameRulesChanged(*result.rewritten);
    ASSERT_TRUE(rewritten.has_value());
    ASSERT_EQ(rewritten->rules.size(), 1u);
    EXPECT_EQ(rewritten->rules[0].name, "randomtickspeed");
    EXPECT_EQ(rewritten->rules[0].intBits, 3u);
}

TEST(ReplayEnvironmentObserverTest, NonBoolCycleRuleIsFilteredButNotNoted) {
    ReplayEnvironmentState               state;
    ReplayEnvironmentObserver            observer(state);
    std::vector<protocol::GameRuleEntry> rules{intRule("dodaylightcycle", 7u), boolRule("pvp", true)};

    ObserveResult const result = observer.observe(PacketIds::GameRulesChanged, protocol::encodeGameRulesChanged(rules));
    EXPECT_FALSE(result.consumed);
    EXPECT_TRUE(state.doDaylightCycle());
    ASSERT_TRUE(result.rewritten.has_value());
    auto const rewritten = protocol::parseGameRulesChanged(*result.rewritten);
    ASSERT_TRUE(rewritten.has_value());
    ASSERT_EQ(rewritten->rules.size(), 1u);
    EXPECT_EQ(rewritten->rules[0].name, "pvp");
}

TEST(ReplayEnvironmentObserverTest, EmptyFilteredRulesAreConsumed) {
    ReplayEnvironmentState               state;
    ReplayEnvironmentObserver            observer(state);
    std::vector<protocol::GameRuleEntry> rules{boolRule("dodaylightcycle", true), boolRule("doweathercycle", false)};

    ObserveResult const result = observer.observe(PacketIds::GameRulesChanged, protocol::encodeGameRulesChanged(rules));
    EXPECT_TRUE(result.consumed);
    EXPECT_FALSE(result.rewritten.has_value());
    EXPECT_TRUE(state.doDaylightCycle());
    EXPECT_FALSE(state.doWeatherCycle());
}

TEST(ReplayEnvironmentObserverTest, DaylightSwallowFlagsComeFromCaller) {
    ReplayEnvironmentState state;
    state.applyStartGame(true, true, true, 0.0f, 0.0f);
    ReplayEnvironmentObserver            observer(state);
    std::vector<protocol::GameRuleEntry> rules{boolRule("dodaylightcycle", true)};

    ObserveResult const swallowed =
        observer.observe(PacketIds::GameRulesChanged, protocol::encodeGameRulesChanged(rules), true, false, false);
    EXPECT_TRUE(swallowed.consumed);
    EXPECT_FALSE(state.doDaylightCycle());

    ObserveResult const accepted =
        observer.observe(PacketIds::GameRulesChanged, protocol::encodeGameRulesChanged(rules), false, false, false);
    EXPECT_TRUE(accepted.consumed);
    EXPECT_TRUE(state.doDaylightCycle());
}

TEST(ReplayEnvironmentObserverTest, UnrelatedRulesForwardUntouched) {
    ReplayEnvironmentState               state;
    ReplayEnvironmentObserver            observer(state);
    std::vector<protocol::GameRuleEntry> rules{boolRule("pvp", false), intRule("randomtickspeed", 4u)};
    std::string const                    payload = protocol::encodeGameRulesChanged(rules);

    ObserveResult const result = observer.observe(PacketIds::GameRulesChanged, payload);
    EXPECT_FALSE(result.consumed);
    EXPECT_FALSE(result.rewritten.has_value());
    EXPECT_TRUE(state.doDaylightCycle());
    EXPECT_TRUE(state.doWeatherCycle());
}

TEST(ReplayEnvironmentObserverTest, MalformedRulesAreIgnored) {
    ReplayEnvironmentState    state;
    ReplayEnvironmentObserver observer(state);

    ObserveResult const result = observer.observe(PacketIds::GameRulesChanged, std::string_view{"\x01", 1});
    EXPECT_FALSE(result.consumed);
    EXPECT_FALSE(result.rewritten.has_value());
    EXPECT_TRUE(state.doDaylightCycle());
}

TEST(ReplayEnvironmentObserverTest, UnrelatedPacketForwardsUntouched) {
    ReplayEnvironmentState    state;
    ReplayEnvironmentObserver observer(state);
    std::string const         payload = "untouched";

    ObserveResult const result = observer.observe(PacketIds::MovePlayer, payload);
    EXPECT_FALSE(result.consumed);
    EXPECT_FALSE(result.weatherEventChanged);
    EXPECT_FALSE(result.cycleRuleFiltered);
    EXPECT_FALSE(result.rewritten.has_value());
    EXPECT_FALSE(state.recordedTime().has_value());
}

TEST(ReplayEnvironmentObserverTest, WeatherLevelEventsReportWeatherEventChanged) {
    ReplayEnvironmentState    state;
    ReplayEnvironmentObserver observer(state);

    for (std::int32_t const eventId : {3001, 3002, 3003, 3004}) {
        ObserveResult const result = observer.observe(PacketIds::LevelEvent, levelEventPayload(eventId, 32768));
        EXPECT_FALSE(result.consumed);
        EXPECT_TRUE(result.weatherEventChanged);
        EXPECT_FALSE(result.cycleRuleFiltered);
        EXPECT_FALSE(result.rewritten.has_value());
    }

    ObserveResult const nonWeather = observer.observe(PacketIds::LevelEvent, levelEventPayload(2001, 0));
    EXPECT_FALSE(nonWeather.consumed);
    EXPECT_FALSE(nonWeather.weatherEventChanged);
    EXPECT_FALSE(nonWeather.cycleRuleFiltered);
    EXPECT_FALSE(nonWeather.rewritten.has_value());
}

TEST(ReplayEnvironmentObserverTest, CycleRuleFilteredTracksPureMixedAndNonCycleRules) {
    ReplayEnvironmentState    state;
    ReplayEnvironmentObserver observer(state);

    std::vector<protocol::GameRuleEntry> const pureRules{boolRule("dodaylightcycle", false)};
    ObserveResult const                        pure =
        observer.observe(PacketIds::GameRulesChanged, protocol::encodeGameRulesChanged(pureRules));
    EXPECT_TRUE(pure.consumed);
    EXPECT_FALSE(pure.weatherEventChanged);
    EXPECT_TRUE(pure.cycleRuleFiltered);
    EXPECT_FALSE(pure.rewritten.has_value());

    std::vector<protocol::GameRuleEntry> const mixedRules{boolRule("doweathercycle", false), boolRule("pvp", true)};
    ObserveResult const                        mixed =
        observer.observe(PacketIds::GameRulesChanged, protocol::encodeGameRulesChanged(mixedRules));
    EXPECT_FALSE(mixed.consumed);
    EXPECT_FALSE(mixed.weatherEventChanged);
    EXPECT_TRUE(mixed.cycleRuleFiltered);
    EXPECT_TRUE(mixed.rewritten.has_value());

    std::vector<protocol::GameRuleEntry> const nonCycleRules{boolRule("pvp", false), intRule("randomtickspeed", 3u)};
    ObserveResult const                        nonCycle =
        observer.observe(PacketIds::GameRulesChanged, protocol::encodeGameRulesChanged(nonCycleRules));
    EXPECT_FALSE(nonCycle.consumed);
    EXPECT_FALSE(nonCycle.weatherEventChanged);
    EXPECT_FALSE(nonCycle.cycleRuleFiltered);
    EXPECT_FALSE(nonCycle.rewritten.has_value());
}

} // namespace
} // namespace playback::core::replay
