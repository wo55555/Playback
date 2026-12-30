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
#include <utility>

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
    // Optional game-thread out parameter, valid only during synchronous dispatch. Only the replay
    // consumer may confirm admission; copying bytes for a later tick does not establish delivery.
    bool* replayRequestAccepted{};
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

class IClientPacketCap {
public:
    virtual ~IClientPacketCap() = default;
    [[nodiscard]] virtual Status installEvents(Events) = 0;
    [[nodiscard]] virtual Status uninstallEvents() = 0;
    [[nodiscard]] virtual Status setPacketCaptureMode(PacketCaptureMode) = 0;
    [[nodiscard]] virtual LocalPlayerRemapResult remapLocalPlayerPacket(
        std::uint16_t packetId, std::string_view payload, LocalPlayerRemapSpec const& spec,
        std::optional<std::uint32_t> serializationMode = std::nullopt
    ) = 0;
};
[[nodiscard]] IClientPacketCap& clientPacketCap(Context&) noexcept;

class IWorldPacketCap {
public:
    virtual ~IWorldPacketCap() = default;
    virtual void setReplayDefaultGameType(std::int32_t gameType) noexcept = 0;
    [[nodiscard]] virtual Status applyPacket(WorldGuard, std::uint16_t id, std::string_view payload) = 0;
};
[[nodiscard]] IWorldPacketCap& worldPacketCap(Context&) noexcept;

namespace client {
[[nodiscard]] inline Status installEvents(Context& ctx, Events events) { return clientPacketCap(ctx).installEvents(std::move(events)); }
[[nodiscard]] inline Status uninstallEvents(Context& ctx) { return clientPacketCap(ctx).uninstallEvents(); }
[[nodiscard]] inline Status setPacketCaptureMode(Context& ctx, PacketCaptureMode mode) { return clientPacketCap(ctx).setPacketCaptureMode(mode); }
// Core checks identity availability, serialization mode and payload before dispatch.
[[nodiscard]] inline LocalPlayerRemapResult remapLocalPlayerPacket(Context& ctx, std::uint16_t packetId, std::string_view payload, LocalPlayerRemapSpec const& spec, std::optional<std::uint32_t> serializationMode = std::nullopt) { return clientPacketCap(ctx).remapLocalPlayerPacket(packetId, payload, spec, serializationMode); }
}
namespace world {
inline void setReplayDefaultGameType(Context& ctx, std::int32_t gameType) noexcept { worldPacketCap(ctx).setReplayDefaultGameType(gameType); }
[[nodiscard]] inline Status applyPacket(Context& ctx, WorldGuard guard, std::uint16_t id, std::string_view payload) { return worldPacketCap(ctx).applyPacket(guard, id, payload); }
}
}
