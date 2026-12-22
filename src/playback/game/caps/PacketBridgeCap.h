#pragma once
#include "playback/game/System.h"
#include "playback/game/caps/WorldTypes.h"
#include "playback/game/caps/SessionCap.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace playback::game {
enum class PacketDirection : std::uint8_t { Inbound, Outbound };
struct PacketView {
    WorldGuard guard{};
    std::uint64_t connectionId{};
    std::uint32_t packetId{};
    PacketDirection direction{PacketDirection::Inbound};
    std::uint8_t subClientId{};
    std::string_view payload;
    std::optional<std::uint32_t> serializationMode;
    bool synthetic{};
};
struct MemorySoundEvent {
    WorldGuard guard{};
    std::string_view soundName;
    std::span<std::uint8_t const> bytes;
    bool is3D{};
    float minDistance{}, maxDistance{}, volume{1.f}, pitch{1.f};
    bool useLegacyMaxDistance{}, isTTS{};
};
struct Events {
    std::function<void(TickSample const&)> tick;
    std::function<void(ClientUpdateSample const&)> update;
    std::function<void(PacketView const&)> packet;
    std::function<void(SessionState const&)> sessionChanged;
    std::function<void(CapabilitySnapshot const&)> capabilitiesChanged;
    std::function<void(std::int32_t)> dimensionPending;
    std::function<void(float)> localViewSample;
    std::function<void(MemorySoundEvent const&)> memorySound;
};
enum class PacketCaptureMode : std::uint8_t { Off, Passive, Recording, Paused, ReplayRequests };
enum class LocalPlayerRemapStatus : std::uint8_t {
    NotApplicable,
    SourceUnresolved,
    NotMatched,
    Remapped,
    Unsupported,
    Failed,
};
struct LocalPlayerRemapSpec {
    std::optional<std::int64_t>  sourceUniqueId;
    std::optional<std::uint64_t> sourceRuntimeId;
    std::optional<UuidBytes>     sourceUuid;
    std::int64_t                 targetUniqueId{};
    std::uint64_t                targetRuntimeId{};
    UuidBytes                    targetUuid{};
};
struct LocalPlayerRemapResult {
    LocalPlayerRemapStatus status{LocalPlayerRemapStatus::NotMatched};
    std::string            payload;
};
namespace client {
[[nodiscard]] Status installEvents(Context&, Events);
[[nodiscard]] Status uninstallEvents(Context&);
[[nodiscard]] Status setPacketCaptureMode(Context&, PacketCaptureMode);
// Core checks identity availability, serialization mode and payload before dispatch.
[[nodiscard]] LocalPlayerRemapResult remapLocalPlayerPacket(
    Context&                     ctx,
    std::uint16_t                packetId,
    std::string_view             payload,
    LocalPlayerRemapSpec const&  spec,
    std::optional<std::uint32_t> serializationMode = std::nullopt
);
}
namespace world {
void setReplayDefaultGameType(Context&, std::int32_t gameType) noexcept;
[[nodiscard]] Status applyPacket(Context&, WorldGuard, std::uint16_t id, std::string_view payload);
}
}
