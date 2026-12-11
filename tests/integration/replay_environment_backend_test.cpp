#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/ReplayWorldSpec.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>

#include "testing/fakes/fake_game_runtime.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

namespace PacketIds = playback::core::protocol::PacketIds;

using playback::core::format::ByteBuffer;
using playback::core::protocol::encodeGameRulesChanged;
using playback::core::protocol::GameRuleEntry;
using playback::core::protocol::GameRuleType;
using playback::testing::fakes::FakeGameRuntime;

// Manual StartGame body walked by applyStartGameEnvironment. A day-cycle stop
// time other than -1 is a locked cycle.
std::string lockedStartGame(int32_t dayCycleStopTime) {
    ByteBuffer buf;
    buf.writeVarInt64(-1);
    buf.writeUnsignedVarInt64(1);
    buf.writeVarInt(1);
    for (int index = 0; index < 5; ++index) {
        buf.writeFloat(0.0f);
    }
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
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeUnsignedVarInt(1);
    buf.writeString("dodaylightcycle");
    buf.writeBool(true);
    buf.writeUnsignedVarInt(1);
    buf.writeBool(true);
    return std::string(buf.view());
}

std::string setTimePayload(int32_t ticks) {
    ByteBuffer buf;
    buf.writeVarInt(ticks);
    return std::string(buf.view());
}

// LevelEvent: varint id, position, zigzag varint data.
std::string levelEventPayload(int32_t eventId, int32_t data) {
    ByteBuffer buf;
    buf.writeVarInt(eventId);
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeVarInt(data);
    return std::string(buf.view());
}

std::string daylightRule(bool value) {
    GameRuleEntry rule;
    rule.name      = "dodaylightcycle";
    rule.editable  = true;
    rule.type      = GameRuleType::Bool;
    rule.boolValue = value;
    GameRuleEntry const rules[]{rule};
    return encodeGameRulesChanged(rules);
}

// Already in a world and unable to launch one, so enterReplayWorld joins immediately
// (ReplayWorldLifecycle's in-world path) and the streamer has an active stream.
struct JoinedBackend {
    FakeGameRuntime          runtime;
    GameRuntimeReplayBackend backend;

    JoinedBackend() : runtime(), backend(runtime) {
        runtime.caps.worldLaunch = false;
        runtime.inWorld          = true;
        ReplayWorldSpec spec;
        spec.levelName = "environment";
        std::string err;
        EXPECT_TRUE(backend.enterReplayWorld(spec, &err));
        EXPECT_TRUE(backend.lifecycle().hasJoinedReplayWorld());
    }

    // Injection is dispatched from the lifecycle tick, and only while joined.
    void flushInjections() { backend.tickWorldLifecycle(0.05f); }
};

TEST(ReplayEnvironmentBackendTest, SetTimeThenTickAppliesAdvancedTime) {
    JoinedBackend harness;

    harness.backend.applyGamePacket(PacketIds::SetTime, setTimePayload(10));
    harness.backend.onTickAdvanced(1, /*bulkSeek=*/false);

    ASSERT_EQ(harness.runtime.appliedWorldTimes.size(), 1u);
    // PC advanceRecordedTime increments a known, cycling clock before the apply.
    EXPECT_EQ(harness.runtime.appliedWorldTimes.back(), 11);
}

TEST(ReplayEnvironmentBackendTest, LockedStartGameSwallowsDaylightRule) {
    JoinedBackend harness;

    harness.backend.applyConfigurationPacket(PacketIds::StartGame, lockedStartGame(1261));
    harness.flushInjections();
    std::size_t const injectedBefore = harness.runtime.injectedPackets.size();

    harness.backend.applyGamePacket(PacketIds::GameRulesChanged, daylightRule(true));
    harness.flushInjections();

    ASSERT_FALSE(harness.runtime.daylightStoppedCalls.empty());
    EXPECT_TRUE(harness.runtime.daylightStoppedCalls.back());
    EXPECT_EQ(harness.runtime.injectedPackets.size(), injectedBefore);
    for (auto const& [packetId, payload] : harness.runtime.injectedPackets) {
        EXPECT_NE(packetId, PacketIds::GameRulesChanged);
        (void)payload;
    }
}

TEST(ReplayEnvironmentBackendTest, ClearOverridePinsWeatherOff) {
    JoinedBackend harness;

    harness.backend.applyGamePacket(PacketIds::LevelEvent, levelEventPayload(3002, 65535));
    harness.backend.applyGamePacket(PacketIds::LevelEvent, levelEventPayload(3001, 65535));
    harness.backend.setWeatherOverride(ReplayWeatherMode::Clear);

    ASSERT_TRUE(harness.runtime.pinnedWeather.has_value());
    auto const [rain, lightning, fog] = *harness.runtime.pinnedWeather;
    EXPECT_EQ(rain, 0.0f);
    EXPECT_EQ(lightning, 0.0f);
    EXPECT_EQ(fog, 0.0f);
}

} // namespace
} // namespace playback::core::replay
