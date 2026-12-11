#include "playback/core/replay/ReplayEnvironmentState.h"
#include "playback/core/replay/ReplayStartGameEnvironment.h"

#include "playback/core/format/ByteBuffer.h"

#include <string>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using playback::core::format::ByteBuffer;

// Android wiring samples: session live, paused/seek/partial unused (daylightRunning only).
EnvironmentApplyInputs androidInputs(bool hasPlayer) {
    EnvironmentApplyInputs in;
    in.sessionActive  = true;
    in.hasPlayer      = hasPlayer;
    in.hasWeather     = hasPlayer;
    in.paused         = false;
    in.seekTargetTick = -1;
    return in;
}

// StartGame body: identity, then LevelSettings through rain/lightning, then one bool rule.
// Day Cycle Stop Time 1261 (!= -1) locks daylight even when the rule says true.
std::string lockedDaylightStartGame() {
    ByteBuffer buf;
    buf.writeVarInt64(-1);
    buf.writeUnsignedVarInt64(1);
    buf.writeVarInt(1);
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeUnsignedInt64(1);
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
    buf.writeVarInt(1261);
    buf.writeUnsignedVarInt(0);
    buf.writeBool(false);
    buf.writeString("");
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeUnsignedVarInt(1);
    buf.writeString("dodaylightcycle");
    buf.writeBool(true);
    buf.writeUnsignedVarInt(1);
    buf.writeBool(true);
    return std::string(buf.view());
}

TEST(ReplayEnvironmentApplyTest, NoPlayerSkipsLevelTimeAndWeather) {
    ReplayEnvironmentState state;
    state.setRecordedTime(1000);
    state.noteStartRaining(65535);

    EnvironmentCommand const cmd = state.evaluate(androidInputs(false));
    EXPECT_FALSE(cmd.applyLevelTime);
    EXPECT_FALSE(cmd.writeWeather);
    EXPECT_FALSE(cmd.writeFog);
    EXPECT_TRUE(cmd.publishTimeState);
    EXPECT_EQ(cmd.recordedTimeTicks, 1000);
}

TEST(ReplayEnvironmentApplyTest, RecordedTimeAndFullRainWithPlayer) {
    ReplayEnvironmentState state;
    state.setRecordedTime(1000);
    state.noteStartRaining(65535);

    EnvironmentApplyInputs in = androidInputs(true);
    in.currentLevelTime       = 0;

    EnvironmentCommand const cmd = state.evaluate(in);
    EXPECT_TRUE(cmd.applyLevelTime);
    EXPECT_EQ(cmd.levelTime, 1000);
    EXPECT_TRUE(cmd.writeWeather);
    EXPECT_FLOAT_EQ(cmd.rain, 1.0f);
    EXPECT_FLOAT_EQ(cmd.lightning, 0.0f);
    EXPECT_TRUE(cmd.writeFog);
    EXPECT_FLOAT_EQ(cmd.fog, 1.0f);
}

TEST(ReplayEnvironmentApplyTest, LockedStartGameStopsDaylightUntilRestore) {
    ReplayEnvironmentState state;
    applyStartGameEnvironment(state, lockedDaylightStartGame());
    state.setRecordedTime(1000);

    EXPECT_TRUE(state.startGameDaylightLocked());
    EXPECT_FALSE(state.doDaylightCycle());

    EnvironmentCommand const locked = state.evaluate(androidInputs(true));
    EXPECT_TRUE(locked.publishTimeState);
    EXPECT_EQ(locked.recordedTimeTicks, 1000);
    EXPECT_FALSE(locked.daylightRunning);

    // Restore copies the locked StartGame rule, so daylight stays stopped.
    state.restoreInitialDaylightCycle();
    EXPECT_FALSE(state.doDaylightCycle());
    EXPECT_FALSE(state.evaluate(androidInputs(true)).daylightRunning);
}

TEST(ReplayEnvironmentApplyTest, DroppedEvaluateKeepsTimeAndFogSentinel) {
    ReplayEnvironmentState state;
    state.setRecordedTime(1000);
    state.noteStartRaining(65535);

    EnvironmentApplyInputs in = androidInputs(true);
    in.currentLevelTime       = 0;

    EnvironmentCommand const first = state.evaluate(in);
    EXPECT_TRUE(first.applyLevelTime);
    EXPECT_EQ(first.levelTime, 1000);
    EXPECT_TRUE(first.writeFog);
    EXPECT_FLOAT_EQ(first.fog, 1.0f);

    // Dropped: no commitApply. Level time still differs; fog sentinel stays at -1.
    EnvironmentCommand const dropped = state.evaluate(in);
    EXPECT_TRUE(dropped.applyLevelTime);
    EXPECT_EQ(dropped.levelTime, 1000);
    EXPECT_TRUE(dropped.writeFog);
    EXPECT_FLOAT_EQ(dropped.fog, 1.0f);

    state.commitApply(dropped);

    in.currentLevelTime = dropped.levelTime;

    EnvironmentCommand const after = state.evaluate(in);
    EXPECT_FALSE(after.applyLevelTime);
    EXPECT_FALSE(after.writeFog);
}

} // namespace
} // namespace playback::core::replay
