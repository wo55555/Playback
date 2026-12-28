#include "playback/core/replay/ReplayEnvironmentObserver.h"

#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"

#include <string>
#include <utility>
#include <vector>

namespace playback::core::replay {

namespace {

constexpr int32_t kStartRaining      = 3001;
constexpr int32_t kStartThunderstorm = 3002;
constexpr int32_t kStopRaining       = 3003;
constexpr int32_t kStopThunderstorm  = 3004;

[[nodiscard]] bool equalsIgnoreCase(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        unsigned char const a       = static_cast<unsigned char>(left[index]);
        unsigned char const b       = static_cast<unsigned char>(right[index]);
        unsigned char const foldedA = a >= 'A' && a <= 'Z' ? static_cast<unsigned char>(a + ('a' - 'A')) : a;
        unsigned char const foldedB = b >= 'A' && b <= 'Z' ? static_cast<unsigned char>(b + ('a' - 'A')) : b;
        if (foldedA != foldedB) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool isCycleRule(std::string_view name) noexcept {
    return equalsIgnoreCase(name, "dodaylightcycle") || equalsIgnoreCase(name, "doweathercycle");
}

} // namespace

ReplayEnvironmentObserver::ReplayEnvironmentObserver(ReplayEnvironmentState& state) noexcept : mState(state) {}

ObserveResult ReplayEnvironmentObserver::observe(
    uint16_t         packetId,
    std::string_view payload,
    bool             processingSnapshot,
    bool             chunkInjectionPending,
    bool             timelineChunksStreaming
) {
    if (packetId == protocol::PacketIds::SetTime) {
        if (auto const parsed = protocol::parseSetTime(payload)) {
            mState.setRecordedTime(parsed->time);
        }
        return {};
    }

    if (packetId == protocol::PacketIds::LevelEvent) {
        auto const parsed = protocol::parseLevelEvent(payload);
        if (!parsed) {
            return {};
        }
        using Update = ReplayEnvironmentState::WeatherUpdate;
        bool const snapshot = processingSnapshot || (chunkInjectionPending && !timelineChunksStreaming);
        auto const update   = snapshot ? Update::Baseline : Update::Timeline;
        switch (parsed->eventId) {
        case kStartRaining:
            mState.noteStartRaining(parsed->data, update);
            return ObserveResult{.weatherEventChanged = true};
        case kStartThunderstorm:
            mState.noteStartThunderstorm(parsed->data, update);
            return ObserveResult{.weatherEventChanged = true};
        case kStopRaining:
            mState.noteStopRaining(update);
            return ObserveResult{.weatherEventChanged = true};
        case kStopThunderstorm:
            mState.noteStopThunderstorm(update);
            return ObserveResult{.weatherEventChanged = true};
        default:
            return {};
        }
    }

    if (packetId != protocol::PacketIds::GameRulesChanged) {
        return {};
    }

    auto const parsed = protocol::parseGameRulesChanged(payload);
    if (!parsed) {
        return {};
    }

    bool hasCycleRule = false;
    for (auto const& rule : parsed->rules) {
        if (equalsIgnoreCase(rule.name, "dodaylightcycle")) {
            if (rule.type == protocol::GameRuleType::Bool) {
                (void)mState.noteDaylightCycleRule(
                    rule.boolValue,
                    processingSnapshot,
                    chunkInjectionPending,
                    timelineChunksStreaming
                );
            }
            hasCycleRule = true;
        } else if (equalsIgnoreCase(rule.name, "doweathercycle")) {
            if (rule.type == protocol::GameRuleType::Bool) {
                mState.noteWeatherCycleRule(rule.boolValue);
            }
            hasCycleRule = true;
        }
    }
    if (!hasCycleRule) {
        return {};
    }

    std::vector<protocol::GameRuleEntry> kept;
    kept.reserve(parsed->rules.size());
    for (auto const& rule : parsed->rules) {
        if (!isCycleRule(rule.name)) {
            kept.push_back(rule);
        }
    }
    // PC consumes an empty filtered packet and does not forward it.
    if (kept.empty()) {
        return ObserveResult{.consumed = true, .cycleRuleFiltered = true};
    }
    auto rewritten = protocol::encodeGameRulesChanged(kept);
    if (rewritten.empty()) {
        return ObserveResult{.consumed = true, .cycleRuleFiltered = true};
    }
    return ObserveResult{
        .consumed          = false,
        .cycleRuleFiltered = true,
        .rewritten         = std::move(rewritten),
    };
}

void applyStartGameEnvironment(ReplayEnvironmentState& state, std::string_view startGamePayload) noexcept {
    // ReplaySession.cpp:272-276. These are the values applied when StartGame is absent.
    protocol::StartGameEnvironmentValues values;
    if (!startGamePayload.empty()) {
        protocol::StartGameEnvironmentValues parsed;
        if (protocol::parseStartGameEnvironment(startGamePayload, parsed)) {
            values = parsed;
        }
    }
    // ReplaySession.cpp:277-295. A locked cycle forces the applied daylight rule
    // false inside ReplayEnvironmentState::applyStartGame, matching the session
    // leaving gameRuleDoDaylightCycle at its default when daylightLocked is set.
    state.applyStartGame(
        values.daylightLocked,
        values.gameRuleDoDaylightCycle,
        values.gameRuleDoWeatherCycle,
        values.rainLevel,
        values.lightningLevel
    );
}

} // namespace playback::core::replay
