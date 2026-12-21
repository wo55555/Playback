#pragma once

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/PacketModels.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace playback::core::recording {

enum class LocalPlayerRemapKind : uint8_t {
    UniqueId,
    RuntimeId,
    Uuid,
    Composite,
};

enum LocalPlayerIdentityBits : uint8_t {
    kIdentityNone      = 0,
    kIdentityUniqueId  = 1u << 0,
    kIdentityRuntimeId = 1u << 1,
    kIdentityUuid      = 1u << 2,
};

struct LocalPlayerRemapDescriptor {
    uint16_t             packetId{0};
    char const*          name{nullptr};
    LocalPlayerRemapKind kind{LocalPlayerRemapKind::RuntimeId};
    uint8_t              identityMask{kIdentityNone};
    bool                 scrubsPrivacyStrings{false};
    bool                 requiresNativeCodec{false};
};

// Authoritative policy table for all 33 clientbound packets that carry local-player identity.
// Entries are kept in strictly ascending packetId order for constexpr binary search.
inline constexpr std::array<LocalPlayerRemapDescriptor, 33> kLocalPlayerRemapPackets{
    {
     {
            core::protocol::PacketIds::StartGame,
            "StartGame",
            LocalPlayerRemapKind::Composite,
            kIdentityUniqueId | kIdentityRuntimeId,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::AddPlayer,
            "AddPlayer",
            LocalPlayerRemapKind::Composite,
            kIdentityUniqueId | kIdentityRuntimeId | kIdentityUuid,
            true,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::AddActor,
            "AddActor",
            LocalPlayerRemapKind::Composite,
            kIdentityUniqueId,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::RemoveActor,
            "RemoveActor",
            LocalPlayerRemapKind::UniqueId,
            kIdentityUniqueId,
            false,
        }, {
            core::protocol::PacketIds::TakeItemActor,
            "TakeItemActor",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
        }, {
            core::protocol::PacketIds::ActorEvent,
            "ActorEvent",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::MobEffect,
            "MobEffect",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
        }, {
            core::protocol::PacketIds::UpdateAttributes,
            "UpdateAttributes",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
        }, {
            core::protocol::PacketIds::PlayerEquipment,
            "PlayerEquipment",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::MobArmorEquipment,
            "MobArmorEquipment",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::PlayerAction,
            "PlayerAction",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
        }, {
            core::protocol::PacketIds::SetActorData,
            "SetActorData",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
        }, {
            core::protocol::PacketIds::SetActorMotion,
            "SetActorMotion",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
        }, {
            core::protocol::PacketIds::SetActorLink,
            "SetActorLink",
            LocalPlayerRemapKind::Composite,
            kIdentityUniqueId,
            false,
        }, {
            core::protocol::PacketIds::Animate,
            "Animate",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::Respawn,
            "Respawn",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
        }, {
            core::protocol::PacketIds::PlayerList,
            "PlayerList",
            LocalPlayerRemapKind::Composite,
            kIdentityUniqueId | kIdentityUuid,
            true,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::BossEvent,
            "BossEvent",
            LocalPlayerRemapKind::UniqueId,
            kIdentityUniqueId,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::UpdateTrade,
            "UpdateTrade",
            LocalPlayerRemapKind::Composite,
            kIdentityUniqueId,
            false,
        }, {
            core::protocol::PacketIds::PlayerSkin,
            "PlayerSkin",
            LocalPlayerRemapKind::Uuid,
            kIdentityUuid,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::SetScore,
            "SetScore",
            LocalPlayerRemapKind::Composite,
            kIdentityUniqueId,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::SetScoreboardIdentity,
            "SetScoreboardIdentity",
            LocalPlayerRemapKind::Composite,
            kIdentityUniqueId,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::SpawnParticleEffect,
            "SpawnParticleEffect",
            LocalPlayerRemapKind::UniqueId,
            kIdentityUniqueId,
            false,
        }, {
            core::protocol::PacketIds::LevelSoundEvent,
            "LevelSoundEvent",
            LocalPlayerRemapKind::UniqueId,
            kIdentityUniqueId,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::Emote,
            "Emote",
            LocalPlayerRemapKind::Composite,
            kIdentityRuntimeId,
            true,
        }, {
            core::protocol::PacketIds::UpdatePlayerGameType,
            "UpdatePlayerGameType",
            LocalPlayerRemapKind::UniqueId,
            kIdentityUniqueId,
            false,
        }, {
            core::protocol::PacketIds::EmoteList,
            "EmoteList",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
        }, {
            core::protocol::PacketIds::MotionPredictionHints,
            "MotionPredictionHints",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
        }, {
            core::protocol::PacketIds::TriggerAnimation,
            "TriggerAnimation",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
        }, {
            core::protocol::PacketIds::UpdateAbilitiesPacket,
            "UpdateAbilitiesPacket",
            LocalPlayerRemapKind::UniqueId,
            kIdentityUniqueId,
            false,
        }, {
            core::protocol::PacketIds::MovementEffect,
            "MovementEffect",
            LocalPlayerRemapKind::RuntimeId,
            kIdentityRuntimeId,
            false,
        }, {
            core::protocol::PacketIds::PlayerUpdateEntityOverridesPacket,
            "PlayerUpdateEntityOverridesPacket",
            LocalPlayerRemapKind::UniqueId,
            kIdentityUniqueId,
            false,
            true, // requiresNativeCodec
        }, {
            core::protocol::PacketIds::PlayerLocation,
            "PlayerLocation",
            LocalPlayerRemapKind::UniqueId,
            kIdentityUniqueId,
            false,
            true, // requiresNativeCodec
        }, }
};

[[nodiscard]] constexpr LocalPlayerRemapDescriptor const* findLocalPlayerRemapDescriptor(uint16_t packetId) noexcept {
    std::size_t low  = 0;
    std::size_t high = kLocalPlayerRemapPackets.size();
    while (low < high) {
        std::size_t const mid   = low + (high - low) / 2;
        uint16_t const    midId = kLocalPlayerRemapPackets[mid].packetId;
        if (midId == packetId) {
            return &kLocalPlayerRemapPackets[mid];
        }
        if (midId < packetId) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return nullptr;
}

[[nodiscard]] constexpr bool isLocalPlayerRemapPacket(uint16_t packetId) noexcept {
    return findLocalPlayerRemapDescriptor(packetId) != nullptr;
}

[[nodiscard]] bool isNativeLocalPlayerRemapPacket(uint16_t packetId) noexcept;

[[nodiscard]] bool canRemapLocalPlayerPacket(uint16_t packetId, protocol::LocalPlayerRemapSpec const& spec) noexcept;

[[nodiscard]] protocol::LocalPlayerRemapStatus
classifyLocalPlayerRemapPrecondition(uint16_t packetId, protocol::LocalPlayerRemapSpec const& spec) noexcept;

bool remapUniqueIdIfMatches(int64_t& value, protocol::LocalPlayerRemapSpec const& spec) noexcept;

bool remapRuntimeIdIfMatches(uint64_t& value, protocol::LocalPlayerRemapSpec const& spec) noexcept;

bool remapUuidIfMatches(std::array<uint8_t, 16>& value, protocol::LocalPlayerRemapSpec const& spec) noexcept;

[[nodiscard]] bool matchesLocalPlayerIdentity(
    std::optional<int64_t>                 uniqueId,
    std::optional<uint64_t>                runtimeId,
    std::optional<std::array<uint8_t, 16>> uuid,
    protocol::LocalPlayerRemapSpec const&     spec
) noexcept;

bool scrubPrivacyString(std::string& value) noexcept;

} // namespace playback::core::recording
