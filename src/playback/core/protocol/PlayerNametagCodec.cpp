#include "playback/core/protocol/PlayerNametagCodec.h"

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

enum class ItemType : std::uint8_t { Byte = 0, Short = 1, String = 4, Long = 7 };

struct MetadataWriter {
    bool        duplicateType;
    std::string bytes = std::string(1, '\0'); // At most five entries, so the count always fits in one byte.

    void header(std::uint32_t key, ItemType type) {
        ++bytes.front();
        appendVarUInt(bytes, key);
        appendVarUInt(bytes, static_cast<std::uint8_t>(type));
        if (duplicateType) appendVarUInt(bytes, static_cast<std::uint8_t>(type));
    }

    void air(std::uint32_t key, std::int16_t value) {
        header(key, ItemType::Short);
        auto const bits = static_cast<std::uint16_t>(value);
        bytes.push_back(static_cast<char>(bits & 0xff));
        bytes.push_back(static_cast<char>(bits >> 8));
    }
};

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
    if (flags) {
        wire.header(kActorDataKeyFlags, ItemType::Long);
        auto const zigzag = (static_cast<std::uint64_t>(*flags) << 1) ^ static_cast<std::uint64_t>(*flags >> 63);
        appendVarUInt(wire.bytes, zigzag);
    }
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

std::string buildDataItemTypeProbePayload(bool duplicateDataItemType) {
    MetadataWriter wire{duplicateDataItemType};
    wire.air(kActorDataKeyAirSupply, 0);
    return buildPlayerNametagSetActorData(0, wire.bytes);
}

} // namespace playback::core::protocol
