#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/protocol/BedrockWireCodec.h"

#include <utility>

namespace playback::core::protocol {
namespace {

void appendVarUInt(std::string& bytes, std::uint64_t value) {
    while (value >= 0x80) {
        bytes.push_back(static_cast<char>((value & 0x7f) | 0x80));
        value >>= 7;
    }
    bytes.push_back(static_cast<char>(value));
}

enum class ItemType : std::uint8_t { Byte, Short, Int, Float, String, Compound, Pos, Long, Vector };

struct MetadataWriter {
    bool        duplicateType;
    std::string bytes = std::string(1, '\0'); // At most five entries, so the count always fits in one byte.

    void header(std::uint32_t key, ItemType type) {
        ++bytes.front();
        appendVarUInt(bytes, key);
        appendVarUInt(bytes, static_cast<std::uint8_t>(type));
        if (duplicateType) appendVarUInt(bytes, static_cast<std::uint8_t>(type));
    }

    void flags(std::uint64_t bits) {
        header(kActorDataKeyFlags, ItemType::Long);
        appendVarUInt(bytes, (bits << 1) ^ (std::uint64_t{0} - (bits >> 63)));
    }

    void air(std::uint32_t key, std::int16_t value) {
        header(key, ItemType::Short);
        auto const bits = static_cast<std::uint16_t>(value);
        bytes.push_back(static_cast<char>(bits & 0xff));
        bytes.push_back(static_cast<char>(bits >> 8));
    }
};

struct ParsedActorData {
    std::uint64_t                runtimeId{};
    ActorAir                     air;
    std::optional<std::uint64_t> flags;
    std::optional<std::uint64_t> flags2;
};

std::optional<ParsedActorData> parseSetActorDataFields(std::string_view bytes, bool duplicateDataItemType) {
    auto var32 = [&]() -> std::optional<std::uint32_t> {
        auto n = readVarUInt(bytes);
        if (!n || *n > UINT32_MAX) return {};
        return static_cast<std::uint32_t>(*n);
    };
    auto skip = [&](std::size_t n) {
        if (n > bytes.size()) return false;
        bytes.remove_prefix(n);
        return true;
    };
    auto id = readVarUInt(bytes);
    auto count = var32();
    if (!id || !count || *count > bytes.size() / 3) return {};
    ParsedActorData result{*id, {}, std::nullopt, std::nullopt};
    for (std::uint32_t i = 0; i < *count; ++i) {
        auto key = var32();
        auto type = var32();
        if (!key || !type || *type > static_cast<unsigned>(ItemType::Vector)
            || (duplicateDataItemType && var32() != type)) return {};
        switch (static_cast<ItemType>(*type)) {
        case ItemType::Byte: if (!skip(1)) return {}; break;
        case ItemType::Short: {
            if (bytes.size() < 2) return {};
            auto value = static_cast<std::int16_t>(static_cast<std::uint8_t>(bytes[0])
                         | (static_cast<std::uint8_t>(bytes[1]) << 8));
            bytes.remove_prefix(2);
            if (*key == kActorDataKeyAirSupply) result.air.airSupply = value;
            if (*key == kActorDataKeyAirSupplyMax) result.air.airSupplyMax = value;
            break;
        }
        case ItemType::Int: if (!var32()) return {}; break;
        case ItemType::Float: if (!skip(4)) return {}; break;
        case ItemType::String: {
            auto length = var32();
            if (!length || !skip(*length)) return {};
            break;
        }
        case ItemType::Compound: return {}; // No length prefix: never guess the next item boundary.
        case ItemType::Pos: if (!var32() || !var32() || !var32()) return {}; break;
        case ItemType::Long: {
            auto encoded = readVarUInt(bytes);
            if (!encoded) return {};
            auto const decoded = (*encoded >> 1) ^ (std::uint64_t{0} - (*encoded & 1));
            if (*key == kActorDataKeyFlags) {
                result.flags = decoded;
                result.air.breathing = (decoded & kActorFlagBreathingMask) != 0;
            } else if (*key == kActorDataKeyFlags2) {
                result.flags2 = decoded;
            }
            break;
        }
        case ItemType::Vector: if (!skip(12)) return {}; break;
        }
    }
    // Validate both property arrays and the tick before publishing even the first field.
    for (bool floats : {false, true}) {
        auto size = var32();
        if (!size || *size > bytes.size() / 2) return {};
        for (std::uint32_t i = 0; i < *size; ++i)
            if (!var32() || !(floats ? skip(4) : var32().has_value())) return {};
    }
    if (!readVarUInt(bytes) || !bytes.empty()) return {};
    return result;
}

} // namespace

bool isLegacyPlaybackPlaceholderName(std::string_view name) noexcept {
    constexpr std::string_view prefix = "__playback_";
    if (name.size() != prefix.size() + 36 || !name.starts_with(prefix)) return false;
    name.remove_prefix(prefix.size());
    for (std::size_t i = 0; i < name.size(); ++i) {
        char const c = name[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f') && !(c >= 'A' && c <= 'F')) {
            return false;
        }
    }
    return true;
}

bool isValidPlayerNametag(std::string_view name) noexcept {
    return !name.empty() && name.size() <= kMaxPlayerNametagBytes && !isLegacyPlaybackPlaceholderName(name);
}

std::string resolveSpawnPlayerName(std::string_view rawName, std::int64_t uniqueId) {
    if (isValidPlayerNametag(rawName)) return std::string(rawName);
    return "Player " + std::to_string(uniqueId);
}

std::int64_t mergeNametagVisibilityFlags(std::int64_t existingLowFlags) noexcept {
    return existingLowFlags | static_cast<std::int64_t>(kActorFlagNametagMask);
}

std::string encodePlayerNametagMetadata(PlayerNametagInput const& input) {
    bool const repair = input.mode == PlayerNametagMode::SpawnRepair;
    // An unreadable live name may already contain formatting that the spawn header lacks.
    bool const writeName = isValidPlayerNametag(input.candidateName)
                        && (!repair || input.liveNameState == LiveNametagState::Empty);
    auto flags = input.existingLowFlags;
    if (flags) *flags = mergeNametagVisibilityFlags(*flags);
    if (repair && !writeName && flags == input.existingLowFlags && input.existingAlwaysShow.value_or(0)) return {};

    MetadataWriter wire{input.duplicateDataItemType};
    if (flags) wire.flags(static_cast<std::uint64_t>(*flags));
    if (writeName) {
        wire.header(kActorDataKeyNametag, ItemType::String);
        appendVarUInt(wire.bytes, input.candidateName.size());
        wire.bytes.append(input.candidateName);
    }
    if (!repair) {
        if (input.airSupply) wire.air(kActorDataKeyAirSupply, *input.airSupply);
        if (input.airSupplyMax) wire.air(kActorDataKeyAirSupplyMax, *input.airSupplyMax);
    }
    wire.header(kActorDataKeyNametagAlwaysShow, ItemType::Byte);
    wire.bytes.push_back('\x01');
    return std::move(wire.bytes);
}

std::string buildPlayerNametagSetActorData(std::uint64_t runtimeId, std::string_view encodedMetadata) {
    if (encodedMetadata.empty()) return {};
    std::string bytes;
    appendVarUInt(bytes, runtimeId);
    bytes.append(encodedMetadata);
    bytes.append(3, '\0'); // Empty integer and float property lists, then tick zero.
    return bytes;
}

std::optional<ActorAirUpdate> parseActorAir(std::string_view bytes, bool duplicateDataItemType) {
    auto parsed = parseSetActorDataFields(bytes, duplicateDataItemType);
    if (!parsed || parsed->air == ActorAir{}) return {};
    return ActorAirUpdate{parsed->runtimeId, parsed->air};
}

std::optional<std::uint64_t> parseActorFlags(std::string_view bytes, bool duplicateDataItemType) {
    auto parsed = parseSetActorDataFields(bytes, duplicateDataItemType);
    if (!parsed) return std::nullopt;
    return parsed->flags;
}

std::optional<ParsedActorFlags> parseActorFlagsBoth(std::string_view bytes, bool duplicateDataItemType) {
    auto parsed = parseSetActorDataFields(bytes, duplicateDataItemType);
    if (!parsed || (!parsed->flags && !parsed->flags2)) return std::nullopt;
    return ParsedActorFlags{parsed->flags, parsed->flags2};
}

std::string buildActorAirSetActorData(
    std::uint64_t runtimeId, ActorAir air, bool duplicateDataItemType, std::optional<std::uint64_t> destinationFlags
) {
    MetadataWriter wire{duplicateDataItemType};
    if (air.breathing && destinationFlags) {
        wire.flags(*air.breathing ? *destinationFlags | kActorFlagBreathingMask
                                  : *destinationFlags & ~kActorFlagBreathingMask);
    } else if (!air.airSupply && !air.airSupplyMax) return {};
    if (air.airSupply) wire.air(kActorDataKeyAirSupply, *air.airSupply);
    if (air.airSupplyMax) wire.air(kActorDataKeyAirSupplyMax, *air.airSupplyMax);
    return buildPlayerNametagSetActorData(runtimeId, wire.bytes);
}

std::string buildDataItemTypeProbePayload(bool duplicateDataItemType) {
    MetadataWriter wire{duplicateDataItemType};
    wire.air(kActorDataKeyAirSupply, 0);
    return buildPlayerNametagSetActorData(0, wire.bytes);
}

} // namespace playback::core::protocol
