#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "playback/game/System.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/game/caps/PersistentWorldCap.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/RenderAudioCap.h"

namespace playback::game {
enum class CapabilityDomain : std::uint8_t {
    Session = 0,
    PacketBridge,
    ActorAccess,
    TerrainAccess,
    PersistentWorld,
    CameraPresentation,
    RenderAudio,
    Count
};

struct CapabilityDomainDescriptor {
    CapabilityDomain domain{};
    std::string_view name;
    std::string_view header;
};

inline constexpr std::array<CapabilityDomainDescriptor, static_cast<std::size_t>(CapabilityDomain::Count)>
    kCapabilityDomains{{
        {CapabilityDomain::Session, "session", "playback/game/caps/SessionCap.h"},
        {CapabilityDomain::PacketBridge, "packet_bridge", "playback/game/caps/PacketBridgeCap.h"},
        {CapabilityDomain::ActorAccess, "actor_access", "playback/game/caps/ActorAccessCap.h"},
        {CapabilityDomain::TerrainAccess, "terrain_access", "playback/game/caps/TerrainAccessCap.h"},
        {CapabilityDomain::PersistentWorld, "persistent_world", "playback/game/caps/PersistentWorldCap.h"},
        {CapabilityDomain::CameraPresentation, "camera_presentation", "playback/game/caps/CameraPresentationCap.h"},
        {CapabilityDomain::RenderAudio, "render_audio", "playback/game/caps/RenderAudioCap.h"},
    }};

class IPlatformHost {
public:
    virtual ~IPlatformHost() = default;
    [[nodiscard]] virtual Context& context() noexcept = 0;
    [[nodiscard]] virtual Context const& context() const noexcept = 0;
    [[nodiscard]] virtual ISystemCap& system() noexcept = 0;
    [[nodiscard]] virtual IClientSessionCap& clientSession() noexcept = 0;
    [[nodiscard]] virtual IWorldSessionCap& worldSession() noexcept = 0;
    [[nodiscard]] virtual IClientPacketCap& clientPackets() noexcept = 0;
    [[nodiscard]] virtual IWorldPacketCap& worldPackets() noexcept = 0;
    [[nodiscard]] virtual IActorAccessCap& actors() noexcept = 0;
    [[nodiscard]] virtual ITerrainAccessCap& terrain() noexcept = 0;
    [[nodiscard]] virtual IPersistentWorldCap& persistentWorld() noexcept = 0;
    [[nodiscard]] virtual ICameraPresentationCap& camera() noexcept = 0;
    [[nodiscard]] virtual IRenderCap& render() noexcept = 0;
    [[nodiscard]] virtual IAudioCap& audio() noexcept = 0;

    [[nodiscard]] CapabilityBits capabilityBits() noexcept { return clientSession().capabilityBits(); }
    [[nodiscard]] CapabilityReport capabilityReport() { return clientSession().capabilities(); }
};
[[nodiscard]] IPlatformHost& host(Context&) noexcept;

class PlatformHost {
public:
    explicit PlatformHost(Context& context) noexcept : mHost(host(context)) {}
    constexpr explicit PlatformHost(IPlatformHost& platformHost) noexcept : mHost(platformHost) {}

    [[nodiscard]] constexpr IPlatformHost& raw() const noexcept { return mHost; }
    [[nodiscard]] Context& context() const noexcept { return mHost.context(); }
    [[nodiscard]] ISystemCap& system() const noexcept { return mHost.system(); }
    [[nodiscard]] IClientSessionCap& clientSession() const noexcept { return mHost.clientSession(); }
    [[nodiscard]] IWorldSessionCap& worldSession() const noexcept { return mHost.worldSession(); }
    [[nodiscard]] IClientPacketCap& clientPackets() const noexcept { return mHost.clientPackets(); }
    [[nodiscard]] IWorldPacketCap& worldPackets() const noexcept { return mHost.worldPackets(); }
    [[nodiscard]] IActorAccessCap& actors() const noexcept { return mHost.actors(); }
    [[nodiscard]] ITerrainAccessCap& terrain() const noexcept { return mHost.terrain(); }
    [[nodiscard]] IPersistentWorldCap& persistentWorld() const noexcept { return mHost.persistentWorld(); }
    [[nodiscard]] ICameraPresentationCap& camera() const noexcept { return mHost.camera(); }
    [[nodiscard]] IRenderCap& render() const noexcept { return mHost.render(); }
    [[nodiscard]] IAudioCap& audio() const noexcept { return mHost.audio(); }
    [[nodiscard]] CapabilityBits capabilityBits() const noexcept { return mHost.capabilityBits(); }
    [[nodiscard]] CapabilityReport capabilityReport() const { return mHost.capabilityReport(); }
    [[nodiscard]] static constexpr bool supportsDomain(CapabilityDomain d) noexcept {
        return static_cast<std::uint8_t>(d) < static_cast<std::uint8_t>(CapabilityDomain::Count);
    }

private:
    IPlatformHost& mHost;
};
}
