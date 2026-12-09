#include "playback/core/replay/ReplayEnvironmentObserver.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"

#include <string>
#include <string_view>
#include <vector>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using playback::core::format::ByteBuffer;
using playback::core::protocol::encodeGameRulesChanged;
using playback::core::protocol::GameRuleEntry;
using playback::core::protocol::GameRuleType;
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

GameRuleEntry boolRule(std::string name, bool value) {
    GameRuleEntry rule;
    rule.name      = std::move(name);
    rule.editable  = true;
    rule.type      = GameRuleType::Bool;
    rule.boolValue = value;
    return rule;
}

GameRuleEntry intRule(std::string name, std::uint32_t bits) {
    GameRuleEntry rule;
    rule.name    = std::move(name);
    rule.type    = GameRuleType::Int;
    rule.intBits = bits;
    return rule;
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
    ReplayEnvironmentState     state;
    ReplayEnvironmentObserver  observer(state);
    std::vector<GameRuleEntry> rules{
        boolRule("doDaylightCycle", false),
        intRule("randomtickspeed", 3u),
        boolRule("DOWEATHERCYCLE", true),
    };

    ObserveResult const result = observer.observe(PacketIds::GameRulesChanged, encodeGameRulesChanged(rules));
    EXPECT_FALSE(result.consumed);
    ASSERT_TRUE(result.rewritten.has_value());
    EXPECT_FALSE(state.doDaylightCycle());
    EXPECT_TRUE(state.doWeatherCycle());

    auto const rewritten = playback::core::protocol::parseGameRulesChanged(*result.rewritten);
    ASSERT_TRUE(rewritten.has_value());
    ASSERT_EQ(rewritten->rules.size(), 1u);
    EXPECT_EQ(rewritten->rules[0].name, "randomtickspeed");
    EXPECT_EQ(rewritten->rules[0].intBits, 3u);
}

TEST(ReplayEnvironmentObserverTest, NonBoolCycleRuleIsFilteredButNotNoted) {
    ReplayEnvironmentState     state;
    ReplayEnvironmentObserver  observer(state);
    std::vector<GameRuleEntry> rules{intRule("dodaylightcycle", 7u), boolRule("pvp", true)};

    ObserveResult const result = observer.observe(PacketIds::GameRulesChanged, encodeGameRulesChanged(rules));
    EXPECT_FALSE(result.consumed);
    EXPECT_TRUE(state.doDaylightCycle());
    ASSERT_TRUE(result.rewritten.has_value());
    auto const rewritten = playback::core::protocol::parseGameRulesChanged(*result.rewritten);
    ASSERT_TRUE(rewritten.has_value());
    ASSERT_EQ(rewritten->rules.size(), 1u);
    EXPECT_EQ(rewritten->rules[0].name, "pvp");
}

TEST(ReplayEnvironmentObserverTest, EmptyFilteredRulesAreConsumed) {
    ReplayEnvironmentState     state;
    ReplayEnvironmentObserver  observer(state);
    std::vector<GameRuleEntry> rules{boolRule("dodaylightcycle", true), boolRule("doweathercycle", false)};

    ObserveResult const result = observer.observe(PacketIds::GameRulesChanged, encodeGameRulesChanged(rules));
    EXPECT_TRUE(result.consumed);
    EXPECT_FALSE(result.rewritten.has_value());
    EXPECT_TRUE(state.doDaylightCycle());
    EXPECT_FALSE(state.doWeatherCycle());
}

TEST(ReplayEnvironmentObserverTest, DaylightSwallowFlagsComeFromCaller) {
    ReplayEnvironmentState state;
    state.applyStartGame(true, true, true, 0.0f, 0.0f);
    ReplayEnvironmentObserver  observer(state);
    std::vector<GameRuleEntry> rules{boolRule("dodaylightcycle", true)};

    ObserveResult const swallowed =
        observer.observe(PacketIds::GameRulesChanged, encodeGameRulesChanged(rules), true, false, false);
    EXPECT_TRUE(swallowed.consumed);
    EXPECT_FALSE(state.doDaylightCycle());

    ObserveResult const accepted =
        observer.observe(PacketIds::GameRulesChanged, encodeGameRulesChanged(rules), false, false, false);
    EXPECT_TRUE(accepted.consumed);
    EXPECT_TRUE(state.doDaylightCycle());
}

TEST(ReplayEnvironmentObserverTest, UnrelatedRulesForwardUntouched) {
    ReplayEnvironmentState     state;
    ReplayEnvironmentObserver  observer(state);
    std::vector<GameRuleEntry> rules{boolRule("pvp", false), intRule("randomtickspeed", 4u)};
    std::string const          payload = encodeGameRulesChanged(rules);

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
    EXPECT_FALSE(result.rewritten.has_value());
    EXPECT_FALSE(state.recordedTime().has_value());
}

} // namespace
} // namespace playback::core::replay
