#include "playback/core/replay/ReplayEnvironmentObserver.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/ports/PacketCodec.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "testing/fake_packet_codec.h"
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

ports::GameRuleEntry boolRule(std::string name, bool value) {
    ports::GameRuleEntry rule;
    rule.name      = std::move(name);
    rule.editable  = true;
    rule.type      = ports::GameRuleType::Bool;
    rule.boolValue = value;
    return rule;
}

class EmptyGameRulesCodec final : public ports::IPacketCodec {
public:
    [[nodiscard]] std::optional<ports::StartGameIdentity>
    parseStartGameIdentity(std::string_view payload) const noexcept override {
        return inner.parseStartGameIdentity(payload);
    }
    [[nodiscard]] bool parseStartGameEnvironment(
        std::string_view                   payload,
        ports::StartGameEnvironmentValues& out
    ) const noexcept override {
        return inner.parseStartGameEnvironment(payload, out);
    }
    [[nodiscard]] std::optional<ports::AddPlayerHeader>
    parseAddPlayerHeader(std::string_view payload) const noexcept override {
        return inner.parseAddPlayerHeader(payload);
    }
    [[nodiscard]] std::string encodeMinimalAddPlayer(ports::MinimalAddPlayerSpec const& spec) const override {
        return inner.encodeMinimalAddPlayer(spec);
    }
    [[nodiscard]] bool parsePlayerListEntries(
        std::string_view                            payload,
        std::vector<ports::PlayerListEntrySummary>& out
    ) const noexcept override {
        return inner.parsePlayerListEntries(payload, out);
    }
    [[nodiscard]] ports::LocalPlayerRemapResult remapLocalPlayerPacket(
        uint16_t                           packetId,
        std::string_view                   payload,
        ports::LocalPlayerRemapSpec const& spec,
        std::optional<uint32_t>            serializationMode = std::nullopt
    ) const override {
        return inner.remapLocalPlayerPacket(packetId, payload, spec, serializationMode);
    }
    [[nodiscard]] ports::PacketTransformResult setPlayerSkinTrusted(
        std::string_view        payload,
        bool                    trusted,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) const override {
        return inner.setPlayerSkinTrusted(payload, trusted, serializationMode);
    }
    [[nodiscard]] ports::PacketTransformResult setPlayerListSkinsTrusted(
        std::string_view        payload,
        bool                    trusted,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) const override {
        return inner.setPlayerListSkinsTrusted(payload, trusted, serializationMode);
    }
    [[nodiscard]] std::string encodeMovePlayer(ports::MovePlayerSpec const& spec) const override {
        return inner.encodeMovePlayer(spec);
    }
    [[nodiscard]] std::string encodeMoveAbsoluteActor(ports::MoveAbsoluteActorSpec const& spec) const override {
        return inner.encodeMoveAbsoluteActor(spec);
    }
    [[nodiscard]] std::optional<ports::LevelChunkHeader>
    parseLevelChunkHeader(std::string_view payload) const noexcept override {
        return inner.parseLevelChunkHeader(payload);
    }
    [[nodiscard]] bool parseSubChunkPacket(std::string_view payload, ports::DecodedSubChunkPacket& out) const override {
        return inner.parseSubChunkPacket(payload, out);
    }
    [[nodiscard]] std::string encodeSubChunkPacket(
        int32_t                                   dimension,
        int32_t                                   centerX,
        int32_t                                   centerY,
        int32_t                                   centerZ,
        std::span<ports::SubChunkEntryData const> entries
    ) const override {
        return inner.encodeSubChunkPacket(dimension, centerX, centerY, centerZ, entries);
    }
    [[nodiscard]] bool
    parseSubChunkPacketEntries(std::string_view payload, std::vector<ports::SubChunkEntryData>& out) const override {
        return inner.parseSubChunkPacketEntries(payload, out);
    }
    [[nodiscard]] std::optional<ports::DecodedSubChunkRequest>
    decodeSubChunkRequestPacket(std::string_view payload) const noexcept override {
        return inner.decodeSubChunkRequestPacket(payload);
    }
    [[nodiscard]] std::string encodeSubChunkResponsePacket(
        int32_t                                                                                             dimension,
        int32_t                                                                                             centerX,
        int32_t                                                                                             centerY,
        int32_t                                                                                             centerZ,
        std::span<ports::SubChunkRequestOffset const>                                                       offsets,
        std::unordered_map<ports::SubChunkCoord, ports::SubChunkEntryData, ports::SubChunkCoordHash> const& index,
        std::size_t* outMatchedCount = nullptr,
        std::size_t* outAllAirCount  = nullptr
    ) const override {
        return inner.encodeSubChunkResponsePacket(
            dimension,
            centerX,
            centerY,
            centerZ,
            offsets,
            index,
            outMatchedCount,
            outAllAirCount
        );
    }
    [[nodiscard]] ports::EncodedPersistentChunkPackets
    encodePersistentChunkPackets(core::format::PersistentChunkColumn const& col) const override {
        return inner.encodePersistentChunkPackets(col);
    }
    [[nodiscard]] std::optional<int32_t>
    extractPacketDimension(uint16_t packetId, std::string_view payload) const noexcept override {
        return inner.extractPacketDimension(packetId, payload);
    }
    [[nodiscard]] std::optional<ports::SetTimePacketView>
    parseSetTime(std::string_view payload) const noexcept override {
        return inner.parseSetTime(payload);
    }
    [[nodiscard]] std::optional<ports::LevelEventPacketView>
    parseLevelEvent(std::string_view payload) const noexcept override {
        return inner.parseLevelEvent(payload);
    }
    [[nodiscard]] std::optional<ports::GameRulesChangedPacketView>
    parseGameRulesChanged(std::string_view payload) const noexcept override {
        return inner.parseGameRulesChanged(payload);
    }
    [[nodiscard]] std::string encodeGameRulesChanged(std::span<ports::GameRuleEntry const>) const override {
        return {};
    }
    [[nodiscard]] std::optional<ports::AddActorHeader>
    parseAddActorHeader(std::string_view payload) const noexcept override {
        return inner.parseAddActorHeader(payload);
    }
    [[nodiscard]] std::optional<ports::ActorSpawnIds>
    parseActorSpawnIds(std::string_view payload) const noexcept override {
        return inner.parseActorSpawnIds(payload);
    }
    [[nodiscard]] std::optional<int64_t> parseRemoveActorUniqueId(std::string_view payload) const noexcept override {
        return inner.parseRemoveActorUniqueId(payload);
    }
    [[nodiscard]] std::string encodeRemoveActor(int64_t uniqueId) const override {
        return inner.encodeRemoveActor(uniqueId);
    }
    [[nodiscard]] std::optional<ports::SetDisplayObjectiveHeader>
    parseSetDisplayObjectiveHeader(std::string_view payload) const noexcept override {
        return inner.parseSetDisplayObjectiveHeader(payload);
    }
    [[nodiscard]] std::optional<std::string>
    parseRemoveObjectiveName(std::string_view payload) const noexcept override {
        return inner.parseRemoveObjectiveName(payload);
    }
    [[nodiscard]] std::string encodeRemoveObjective(std::string_view objectiveName) const override {
        return inner.encodeRemoveObjective(objectiveName);
    }
    [[nodiscard]] std::optional<ports::ContainerOpenHeader>
    parseContainerOpenHeader(std::string_view payload) const noexcept override {
        return inner.parseContainerOpenHeader(payload);
    }
    [[nodiscard]] std::optional<ports::ContainerCloseHeader>
    parseContainerCloseHeader(std::string_view payload) const noexcept override {
        return inner.parseContainerCloseHeader(payload);
    }
    [[nodiscard]] std::string
    encodeContainerClose(int8_t containerId, int8_t containerType, bool serverInitiatedClose) const override {
        return inner.encodeContainerClose(containerId, containerType, serverInitiatedClose);
    }
    [[nodiscard]] std::optional<ports::UpdateTradeHeader>
    parseUpdateTradeHeader(std::string_view payload) const noexcept override {
        return inner.parseUpdateTradeHeader(payload);
    }
    [[nodiscard]] std::optional<ports::UpdateEquipHeader>
    parseUpdateEquipHeader(std::string_view payload) const noexcept override {
        return inner.parseUpdateEquipHeader(payload);
    }
    [[nodiscard]] std::optional<ports::ChangeDimensionTarget>
    parseChangeDimension(std::string_view payload) const noexcept override {
        return inner.parseChangeDimension(payload);
    }

private:
    playback::testing::FakePacketCodec inner;
};

struct RestorePacketCodec {
    ports::IPacketCodec* previous;
    ~RestorePacketCodec() { ports::setPacketCodec(previous); }
};

ports::GameRuleEntry intRule(std::string name, std::uint32_t bits) {
    ports::GameRuleEntry rule;
    rule.name    = std::move(name);
    rule.type    = ports::GameRuleType::Int;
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
    ReplayEnvironmentState            state;
    ReplayEnvironmentObserver         observer(state);
    std::vector<ports::GameRuleEntry> rules{
        boolRule("doDaylightCycle", false),
        intRule("randomtickspeed", 3u),
        boolRule("DOWEATHERCYCLE", true),
    };

    ObserveResult const result =
        observer.observe(PacketIds::GameRulesChanged, ports::packetCodec().encodeGameRulesChanged(rules));
    EXPECT_FALSE(result.consumed);
    ASSERT_TRUE(result.rewritten.has_value());
    EXPECT_FALSE(state.doDaylightCycle());
    EXPECT_TRUE(state.doWeatherCycle());

    auto const rewritten = ports::packetCodec().parseGameRulesChanged(*result.rewritten);
    ASSERT_TRUE(rewritten.has_value());
    ASSERT_EQ(rewritten->rules.size(), 1u);
    EXPECT_EQ(rewritten->rules[0].name, "randomtickspeed");
    EXPECT_EQ(rewritten->rules[0].intBits, 3u);
}

TEST(ReplayEnvironmentObserverTest, NonBoolCycleRuleIsFilteredButNotNoted) {
    ReplayEnvironmentState            state;
    ReplayEnvironmentObserver         observer(state);
    std::vector<ports::GameRuleEntry> rules{intRule("dodaylightcycle", 7u), boolRule("pvp", true)};

    ObserveResult const result =
        observer.observe(PacketIds::GameRulesChanged, ports::packetCodec().encodeGameRulesChanged(rules));
    EXPECT_FALSE(result.consumed);
    EXPECT_TRUE(state.doDaylightCycle());
    ASSERT_TRUE(result.rewritten.has_value());
    auto const rewritten = ports::packetCodec().parseGameRulesChanged(*result.rewritten);
    ASSERT_TRUE(rewritten.has_value());
    ASSERT_EQ(rewritten->rules.size(), 1u);
    EXPECT_EQ(rewritten->rules[0].name, "pvp");
}

TEST(ReplayEnvironmentObserverTest, EmptyFilteredRulesAreConsumed) {
    ReplayEnvironmentState            state;
    ReplayEnvironmentObserver         observer(state);
    std::vector<ports::GameRuleEntry> rules{boolRule("dodaylightcycle", true), boolRule("doweathercycle", false)};

    ObserveResult const result =
        observer.observe(PacketIds::GameRulesChanged, ports::packetCodec().encodeGameRulesChanged(rules));
    EXPECT_TRUE(result.consumed);
    EXPECT_FALSE(result.rewritten.has_value());
    EXPECT_TRUE(state.doDaylightCycle());
    EXPECT_FALSE(state.doWeatherCycle());
}

TEST(ReplayEnvironmentObserverTest, DaylightSwallowFlagsComeFromCaller) {
    ReplayEnvironmentState state;
    state.applyStartGame(true, true, true, 0.0f, 0.0f);
    ReplayEnvironmentObserver         observer(state);
    std::vector<ports::GameRuleEntry> rules{boolRule("dodaylightcycle", true)};

    ObserveResult const swallowed = observer.observe(
        PacketIds::GameRulesChanged,
        ports::packetCodec().encodeGameRulesChanged(rules),
        true,
        false,
        false
    );
    EXPECT_TRUE(swallowed.consumed);
    EXPECT_FALSE(state.doDaylightCycle());

    ObserveResult const accepted = observer.observe(
        PacketIds::GameRulesChanged,
        ports::packetCodec().encodeGameRulesChanged(rules),
        false,
        false,
        false
    );
    EXPECT_TRUE(accepted.consumed);
    EXPECT_TRUE(state.doDaylightCycle());
}

TEST(ReplayEnvironmentObserverTest, UnrelatedRulesForwardUntouched) {
    ReplayEnvironmentState            state;
    ReplayEnvironmentObserver         observer(state);
    std::vector<ports::GameRuleEntry> rules{boolRule("pvp", false), intRule("randomtickspeed", 4u)};
    std::string const                 payload = ports::packetCodec().encodeGameRulesChanged(rules);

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

    std::vector<ports::GameRuleEntry> const pureRules{boolRule("dodaylightcycle", false)};
    ObserveResult const                     pure =
        observer.observe(PacketIds::GameRulesChanged, ports::packetCodec().encodeGameRulesChanged(pureRules));
    EXPECT_TRUE(pure.consumed);
    EXPECT_FALSE(pure.weatherEventChanged);
    EXPECT_TRUE(pure.cycleRuleFiltered);
    EXPECT_FALSE(pure.rewritten.has_value());

    std::vector<ports::GameRuleEntry> const mixedRules{boolRule("doweathercycle", false), boolRule("pvp", true)};
    ObserveResult const                     mixed =
        observer.observe(PacketIds::GameRulesChanged, ports::packetCodec().encodeGameRulesChanged(mixedRules));
    EXPECT_FALSE(mixed.consumed);
    EXPECT_FALSE(mixed.weatherEventChanged);
    EXPECT_TRUE(mixed.cycleRuleFiltered);
    EXPECT_TRUE(mixed.rewritten.has_value());

    std::vector<ports::GameRuleEntry> const nonCycleRules{boolRule("pvp", false), intRule("randomtickspeed", 3u)};
    ObserveResult const                     nonCycle =
        observer.observe(PacketIds::GameRulesChanged, ports::packetCodec().encodeGameRulesChanged(nonCycleRules));
    EXPECT_FALSE(nonCycle.consumed);
    EXPECT_FALSE(nonCycle.weatherEventChanged);
    EXPECT_FALSE(nonCycle.cycleRuleFiltered);
    EXPECT_FALSE(nonCycle.rewritten.has_value());
}

TEST(ReplayEnvironmentObserverTest, EmptyGameRulesRewriteIsConsumed) {
    ReplayEnvironmentState            state;
    ReplayEnvironmentObserver         observer(state);
    std::vector<ports::GameRuleEntry> rules{boolRule("dodaylightcycle", false), boolRule("pvp", true)};
    std::string const                 payload = ports::packetCodec().encodeGameRulesChanged(rules);

    EmptyGameRulesCodec emptyCodec;
    RestorePacketCodec  restore{ports::tryPacketCodec()};
    ports::setPacketCodec(&emptyCodec);

    ObserveResult const result = observer.observe(PacketIds::GameRulesChanged, payload);
    EXPECT_TRUE(result.consumed);
    EXPECT_FALSE(result.rewritten.has_value());
}

} // namespace
} // namespace playback::core::replay
