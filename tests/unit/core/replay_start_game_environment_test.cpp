#include "playback/core/replay/ReplayStartGameEnvironment.h"

#include "playback/core/format/ByteBuffer.h"

#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using playback::core::format::ByteBuffer;

struct RuleSpec {
    std::string_view name;
    uint32_t         type{1};
    bool             boolValue{true};
    int32_t          intValue{0};
};

void writeIdentity(ByteBuffer& buf) {
    buf.writeVarInt64(-1);
    buf.writeUnsignedVarInt64(1);
    buf.writeVarInt(1);
    buf.writeFloat(1.0f);
    buf.writeFloat(2.0f);
    buf.writeFloat(3.0f);
    buf.writeFloat(0.0f);
    buf.writeFloat(90.0f);
}

void writeLevelPrefix(ByteBuffer& buf, int32_t dayCycleStopTime, float rain, float lightning) {
    buf.writeUnsignedInt64(7);
    buf.writeByte(0);
    buf.writeByte(0);
    buf.writeString("minecraft:plains");
    buf.writeVarInt(0);
    buf.writeVarInt(1);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeVarInt(2);
    buf.writeVarInt(0);
    buf.writeVarInt(64);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeVarInt(dayCycleStopTime);
    buf.writeUnsignedVarInt(0);
    buf.writeBool(false);
    buf.writeString("");
    buf.writeFloat(rain);
    buf.writeFloat(lightning);
}

void writeRules(ByteBuffer& buf, std::initializer_list<RuleSpec> rules) {
    buf.writeUnsignedVarInt(static_cast<uint32_t>(rules.size()));
    for (auto const& rule : rules) {
        buf.writeString(rule.name);
        buf.writeBool(true);
        buf.writeUnsignedVarInt(rule.type);
        if (rule.type == 1u) {
            buf.writeBool(rule.boolValue);
        } else if (rule.type == 2u) {
            buf.writeVarInt(rule.intValue);
        }
    }
}

std::string payload(int32_t dayCycleStopTime, float rain, float lightning, std::initializer_list<RuleSpec> rules) {
    ByteBuffer buf;
    writeIdentity(buf);
    writeLevelPrefix(buf, dayCycleStopTime, rain, lightning);
    writeRules(buf, rules);
    return std::string(buf.view());
}

TEST(ReplayStartGameEnvironmentTest, UnlockedCycleKeepsBothRules) {
    ReplayEnvironmentState state;
    std::string const      body = payload(
        -1,
        0.25f,
        0.5f,
        {
            {"doDayLightCycle", 1u, true,  0},
            {"doWeatherCycle",  1u, false, 0},
    }
    );

    applyStartGameEnvironment(state, body);

    EXPECT_FALSE(state.startGameDaylightLocked());
    EXPECT_TRUE(state.doDaylightCycle());
    EXPECT_TRUE(state.initialDoDaylightCycle());
    EXPECT_FALSE(state.doWeatherCycle());
    EXPECT_NEAR(state.recordedRain(), 0.25f, 1e-4f);
    EXPECT_NEAR(state.recordedLightning(), 0.5f, 1e-4f);
}

TEST(ReplayStartGameEnvironmentTest, LockedStopTimeForcesDaylightOff) {
    ReplayEnvironmentState state;
    std::string const      body = payload(
        1261,
        0.0f,
        1.0f,
        {
            {"DODAYLIGHTCYCLE", 1u, true, 0},
            {"DoWeatherCycle",  1u, true, 0},
    }
    );

    applyStartGameEnvironment(state, body);

    EXPECT_TRUE(state.startGameDaylightLocked());
    EXPECT_FALSE(state.doDaylightCycle());
    EXPECT_FALSE(state.initialDoDaylightCycle());
    EXPECT_TRUE(state.doWeatherCycle());
    EXPECT_EQ(state.recordedRain(), 0.0f);
    EXPECT_NEAR(state.recordedLightning(), 1.0f, 1e-4f);
}

TEST(ReplayStartGameEnvironmentTest, MissingRulesStayAtSessionDefaults) {
    ReplayEnvironmentState state;
    std::string const      body = payload(
        -1,
        0.0f,
        0.0f,
        {
            {"commandBlockOutput", 1u, true,  0},
            {"randomTickSpeed",    2u, false, 3},
    }
    );

    applyStartGameEnvironment(state, body);

    EXPECT_FALSE(state.startGameDaylightLocked());
    EXPECT_TRUE(state.doDaylightCycle());
    EXPECT_TRUE(state.doWeatherCycle());
}

TEST(ReplayStartGameEnvironmentTest, AbsentAndTruncatedPayloadsUseDefaults) {
    ReplayEnvironmentState absent;
    applyStartGameEnvironment(absent, {});
    EXPECT_FALSE(absent.startGameDaylightLocked());
    EXPECT_TRUE(absent.doDaylightCycle());
    EXPECT_TRUE(absent.doWeatherCycle());
    EXPECT_EQ(absent.recordedRain(), 0.0f);
    EXPECT_EQ(absent.recordedLightning(), 0.0f);

    ReplayEnvironmentState prior;
    prior.applyStartGame(true, false, false, 0.75f, 0.75f);
    applyStartGameEnvironment(prior, std::string_view{"\x01", 1});
    EXPECT_FALSE(prior.startGameDaylightLocked());
    EXPECT_TRUE(prior.doDaylightCycle());
    EXPECT_TRUE(prior.doWeatherCycle());
    EXPECT_EQ(prior.recordedRain(), 0.0f);
    EXPECT_EQ(prior.recordedLightning(), 0.0f);
}

} // namespace
} // namespace playback::core::replay
