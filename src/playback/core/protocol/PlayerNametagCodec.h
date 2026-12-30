#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace playback::core::protocol {

inline constexpr std::uint32_t kActorFlagOnFire              = 0;
inline constexpr std::uint32_t kActorFlagSneaking            = 1;
inline constexpr std::uint32_t kActorFlagSprinting           = 3;
inline constexpr std::uint32_t kActorFlagCanShowNametag    = 14;
inline constexpr std::uint32_t kActorFlagAlwaysShowNametag = 15;
inline constexpr std::uint32_t kActorFlagUsingItem           = 4;
inline constexpr std::uint32_t kActorFlagInvisible           = 5;
inline constexpr std::uint32_t kActorFlagGliding             = 32;
inline constexpr std::uint32_t kActorFlagSwimming            = 57;
inline constexpr std::uint32_t kActorFlagBlocking            = 72;
inline constexpr std::uint32_t kActorFlagTransitionBlocking  = 73;
inline constexpr std::uint32_t kActorFlagSleeping            = 76;
inline constexpr std::uint32_t kActorFlagHiddenWhenInvisible = 89;
inline constexpr std::uint32_t kActorFlagCrawling            = 114;
inline constexpr std::uint64_t kActorFlagUsingItemMask       = std::uint64_t{1} << kActorFlagUsingItem;
inline constexpr std::uint64_t kActorFlagBreathingMask       = std::uint64_t{1} << 35;
inline constexpr std::uint64_t kActorFlagNametagMask =
    (std::uint64_t{1} << kActorFlagCanShowNametag) | (std::uint64_t{1} << kActorFlagAlwaysShowNametag);

inline constexpr std::uint32_t kActorDataKeyFlags             = 0;
inline constexpr std::uint32_t kActorDataKeyNametag           = 4;
inline constexpr std::uint32_t kActorDataKeyAirSupply         = 7;
inline constexpr std::uint32_t kActorDataKeyAirSupplyMax      = 42;
inline constexpr std::uint32_t kActorDataKeyNametagAlwaysShow = 81;
inline constexpr std::uint32_t kActorDataKeyFlags2            = 92;
inline constexpr std::size_t   kMaxPlayerNametagBytes         = 256;

enum class LiveNametagState : std::uint8_t { Unreadable, Empty, NonEmpty };
enum class PlayerNametagMode : std::uint8_t { FullSnapshot, SpawnRepair };

struct ActorAir {
    std::optional<std::int16_t> airSupply;
    std::optional<std::int16_t> airSupplyMax;
    std::optional<bool>         breathing{};
    bool operator==(ActorAir const&) const = default;

    void merge(ActorAir const& delta) {
        if (delta.airSupply) airSupply = delta.airSupply;
        if (delta.airSupplyMax) airSupplyMax = delta.airSupplyMax;
        if (delta.breathing.has_value()) breathing = delta.breathing;
    }
};

struct ActorAirUpdate {
    std::uint64_t runtimeId{};
    ActorAir      air;
};

struct ParsedActorFlags {
    std::optional<std::uint64_t> low;
    std::optional<std::uint64_t> high;
};

[[nodiscard]] std::optional<ActorAirUpdate> parseActorAir(std::string_view payload, bool duplicateDataItemType = false);
[[nodiscard]] std::optional<std::uint64_t> parseActorFlags(std::string_view payload, bool duplicateDataItemType = false);
[[nodiscard]] std::optional<ParsedActorFlags> parseActorFlagsBoth(std::string_view payload, bool duplicateDataItemType = false);
// Key 0 is a whole word. Only emit it with a fresh flags word from the destination actor.
[[nodiscard]] std::string buildActorAirSetActorData(
    std::uint64_t runtimeId, ActorAir air, bool duplicateDataItemType = false,
    std::optional<std::uint64_t> destinationFlags = std::nullopt
);

struct PlayerNametagInput {
    std::optional<std::int64_t> existingLowFlags;
    LiveNametagState            liveNameState{LiveNametagState::Unreadable};
    std::optional<std::uint8_t> existingAlwaysShow;
    std::optional<std::int16_t> airSupply;
    std::optional<std::int16_t> airSupplyMax;
    std::string_view            candidateName;
    PlayerNametagMode           mode{PlayerNametagMode::FullSnapshot};
    bool                        duplicateDataItemType{false};
};

[[nodiscard]] bool isLegacyPlaybackPlaceholderName(std::string_view name) noexcept;
[[nodiscard]] bool isValidPlayerNametag(std::string_view name) noexcept;
[[nodiscard]] std::string resolveSpawnPlayerName(std::string_view rawName, std::int64_t uniqueId);
[[nodiscard]] std::int64_t mergeNametagVisibilityFlags(std::int64_t existingLowFlags) noexcept;
[[nodiscard]] std::string encodePlayerNametagMetadata(PlayerNametagInput const& input);
[[nodiscard]] std::string buildPlayerNametagSetActorData(std::uint64_t runtimeId, std::string_view encodedMetadata);
[[nodiscard]] std::string buildDataItemTypeProbePayload(bool duplicateDataItemType);

} // namespace playback::core::protocol
