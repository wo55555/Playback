#include "playback/core/replay/ReplayEnvironmentObserver.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/ports/PacketCodec.h"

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
        if (auto const parsed = ports::packetCodec().parseSetTime(payload)) {
            mState.setRecordedTime(parsed->time);
        }
        return {};
    }

    if (packetId == protocol::PacketIds::LevelEvent) {
        auto const parsed = ports::packetCodec().parseLevelEvent(payload);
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

    auto const parsed = ports::packetCodec().parseGameRulesChanged(payload);
    if (!parsed) {
        return {};
    }

    bool hasCycleRule = false;
    for (auto const& rule : parsed->rules) {
        if (equalsIgnoreCase(rule.name, "dodaylightcycle")) {
            if (rule.type == ports::GameRuleType::Bool) {
                (void)mState.noteDaylightCycleRule(
                    rule.boolValue,
                    processingSnapshot,
                    chunkInjectionPending,
                    timelineChunksStreaming
                );
            }
            hasCycleRule = true;
        } else if (equalsIgnoreCase(rule.name, "doweathercycle")) {
            if (rule.type == ports::GameRuleType::Bool) {
                mState.noteWeatherCycleRule(rule.boolValue);
            }
            hasCycleRule = true;
        }
    }
    if (!hasCycleRule) {
        return {};
    }

    std::vector<ports::GameRuleEntry> kept;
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
    auto rewritten = ports::packetCodec().encodeGameRulesChanged(kept);
    if (rewritten.empty()) {
        return ObserveResult{.consumed = true, .cycleRuleFiltered = true};
    }
    return ObserveResult{
        .consumed          = false,
        .cycleRuleFiltered = true,
        .rewritten         = std::move(rewritten),
    };
}

} // namespace playback::core::replay
