#include "playback/core/replay/ReplayStartGameEnvironment.h"

#include "playback/core/format/ByteBuffer.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>

namespace playback::core::replay {

namespace {

constexpr uint64_t kMaxWireStringLength = 32768;
constexpr int32_t  kDayCycleUnlocked    = -1;

// GameRule::Type. StartGame rules use the same tags as GameRulesChanged, except
// an Int value is a zigzag varint rather than a raw little-endian uint32.
constexpr uint32_t kRuleInvalid = 0;
constexpr uint32_t kRuleBool    = 1;
constexpr uint32_t kRuleInt     = 2;
constexpr uint32_t kRuleFloat   = 3;

struct StartGameEnvironmentValues {
    bool  daylightLocked{false};
    bool  gameRuleDoDaylightCycle{true};
    bool  gameRuleDoWeatherCycle{true};
    float rainLevel{0.0f};
    float lightningLevel{0.0f};
};

[[nodiscard]] bool skipString(format::ByteBuffer& buf) noexcept {
    auto const text = buf.getString(kMaxWireStringLength);
    return static_cast<bool>(text);
}

[[nodiscard]] bool skipBool(format::ByteBuffer& buf) noexcept {
    auto const value = buf.getByte();
    return static_cast<bool>(value);
}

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

// Identity header shared with parseStartGameIdentity: zigzag unique id,
// unsigned-varint runtime id, zigzag game type, three floats, two floats.
[[nodiscard]] bool skipPlayerIdentity(format::ByteBuffer& buf) noexcept {
    if (!buf.getVarInt64() || !buf.getUnsignedVarInt64() || !buf.getVarInt()) {
        return false;
    }
    for (int index = 0; index < 5; ++index) {
        if (!buf.getFloat()) {
            return false;
        }
    }
    return true;
}

// LevelSettings fields that precede rain and lightning on the 1.26.60 manual
// body. Verified against a recorded 1.26.60 StartGame payload: the walk lands
// on rain 0, lightning 0, and then the game-rule array.
[[nodiscard]] bool readWeather(format::ByteBuffer& buf, StartGameEnvironmentValues& out) noexcept {
    if (!buf.getUnsignedInt64()) {
        return false;
    }
    auto const biomeType = buf.getByte();
    auto const biomeHigh = buf.getByte();
    if (!biomeType || !biomeHigh || !skipString(buf)) {
        return false;
    }
    if (!buf.getVarInt() || !buf.getVarInt() || !buf.getVarInt() || !skipBool(buf) || !buf.getVarInt()) {
        return false;
    }
    if (!buf.getVarInt() || !buf.getVarInt() || !buf.getVarInt()) {
        return false;
    }
    if (!skipBool(buf) || !buf.getVarInt() || !skipBool(buf) || !skipBool(buf) || !skipBool(buf)) {
        return false;
    }

    // Unlocked worlds write -1. A locked world writes the frozen time of day.
    auto const dayCycleStopTime = buf.getVarInt();
    if (!dayCycleStopTime) {
        return false;
    }
    out.daylightLocked = dayCycleStopTime.value() != kDayCycleUnlocked;

    if (!buf.getUnsignedVarInt() || !skipBool(buf) || !skipString(buf)) {
        return false;
    }
    auto const rain      = buf.getFloat();
    auto const lightning = buf.getFloat();
    if (!rain || !lightning || !std::isfinite(rain.value()) || !std::isfinite(lightning.value())) {
        return false;
    }
    out.rainLevel      = rain.value();
    out.lightningLevel = lightning.value();
    return true;
}

[[nodiscard]] bool skipRuleValue(format::ByteBuffer& buf, uint32_t type) noexcept {
    switch (type) {
    case kRuleInvalid:
        return true;
    case kRuleBool:
        return skipBool(buf);
    case kRuleInt:
        return static_cast<bool>(buf.getVarInt());
    case kRuleFloat: {
        auto const value = buf.getFloat();
        return value && std::isfinite(value.value());
    }
    default:
        return false;
    }
}

// Rule order matches GameRules::GameRulesIndex, but only the two names the PC
// session reads are kept. A missing name stays at the session default of true.
[[nodiscard]] bool readCycleRules(format::ByteBuffer& buf, StartGameEnvironmentValues& out) noexcept {
    auto const count = buf.getUnsignedVarInt();
    if (!count) {
        return false;
    }
    for (uint32_t index = 0; index < count.value(); ++index) {
        auto const name = buf.getString(kMaxWireStringLength);
        if (!name || !skipBool(buf)) {
            return false;
        }
        auto const type = buf.getUnsignedVarInt();
        if (!type) {
            return false;
        }
        bool const isDaylight = equalsIgnoreCase(name.value(), "dodaylightcycle");
        bool const isWeather  = equalsIgnoreCase(name.value(), "doweathercycle");
        if ((isDaylight || isWeather) && type.value() == kRuleBool) {
            auto const value = buf.getByte();
            if (!value || value.value() > 1u) {
                return false;
            }
            if (isDaylight) {
                out.gameRuleDoDaylightCycle = value.value() != 0u;
            } else {
                out.gameRuleDoWeatherCycle = value.value() != 0u;
            }
            continue;
        }
        if (!skipRuleValue(buf, type.value())) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool parseStartGameEnvironment(std::string_view payload, StartGameEnvironmentValues& out) noexcept {
    format::ByteBuffer buf(payload);
    if (!skipPlayerIdentity(buf) || !readWeather(buf, out) || !readCycleRules(buf, out)) {
        return false;
    }
    return true;
}

} // namespace

void applyStartGameEnvironment(ReplayEnvironmentState& state, std::string_view startGamePayload) noexcept {
    // ReplaySession.cpp:272-276. These are the values applied when StartGame is absent.
    StartGameEnvironmentValues values;
    if (!startGamePayload.empty()) {
        StartGameEnvironmentValues parsed;
        if (parseStartGameEnvironment(startGamePayload, parsed)) {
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
