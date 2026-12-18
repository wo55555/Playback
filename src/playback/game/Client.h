#pragma once

#include "playback/game/System.h"

namespace playback::game {

enum class RefreshReason : std::uint8_t { Startup, WorldEnter, WorldLeave, DimensionChange, ResourcePackMount, Manual };

struct SessionState {
    bool          inWorld{false};
    bool          worldReady{false};
    bool          networkReady{false};
    std::int32_t  dimensionId{0};
    std::int64_t  localActorId{0};
    std::uint64_t localRuntimeId{0};
    std::int32_t  gameType{0};
    WorldGuard    guard{};
};

struct TickSample {
    std::uint64_t tickIndex{0};
    double        deltaSeconds{0.0};
    std::int64_t  steadyTimeNs{0};
    WorldGuard    guard{};
};

enum class PacketDirection : std::uint8_t { Inbound, Outbound };

struct PacketView {
    std::uint32_t       packetId{0};
    PacketDirection     direction{PacketDirection::Inbound};
    std::uint8_t        subClientId{0};
    const std::uint8_t* data{nullptr};
    std::size_t         size{0};
};

// Only client ticks advance simulation. Packet callbacks may run concurrently on network threads;
// other callbacks run on the game thread. References and packet bytes expire on callback return.
struct IngressCallbacks {
    std::function<void(const TickSample&)>         onClientTick;
    std::function<void(const PacketView&)>         onPacket;
    std::function<void(const SessionState&)>       onSessionChanged;
    std::function<void(const CapabilitySnapshot&)> onCapabilitiesChanged;
};

namespace client {

// Game thread except for thread-safe snapshot reads. Probe and refresh publish measured states
// even on failure. Refresh before notifying session changes and after mount changes.
[[nodiscard]] Status             probeStartup(Context&);
[[nodiscard]] CapabilitySnapshot capabilitySnapshot(Context&);
[[nodiscard]] Status             refreshCapabilities(Context&, RefreshReason reason);
[[nodiscard]] SessionState       sessionState(Context&);

// Successful installation owns the callbacks. Detach closes admission; quiesce outside callbacks
// and without their locks before destroying captured targets. Both shutdown steps are idempotent.
[[nodiscard]] Status installIngress(Context&, IngressCallbacks callbacks);
[[nodiscard]] Status detachIngress(Context&);
[[nodiscard]] Status quiesceCallbacks(Context&);
// Consume or copy all bytes before returning. Reject stale guards before delivery.
[[nodiscard]] Status
sendPacketToClient(Context&, WorldGuard guard, std::uint32_t packetId, const std::uint8_t* data, std::size_t size);
// Release on the game thread only after all queues have settled and workers have joined.
[[nodiscard]] Status releaseResources(Context&);

} // namespace client
} // namespace playback::game
