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

class PlatformHost {
public:
    explicit constexpr PlatformHost(Context& context) noexcept : mContext(context) {}

    [[nodiscard]] constexpr Context& context() const noexcept { return mContext; }
    [[nodiscard]] CapabilityBits capabilityBits() const noexcept { return client::capabilityBits(mContext); }
    [[nodiscard]] CapabilityReport capabilityReport() const { return client::capabilities(mContext); }
    [[nodiscard]] static constexpr bool supportsDomain(CapabilityDomain d) noexcept {
        return static_cast<std::uint8_t>(d) < static_cast<std::uint8_t>(CapabilityDomain::Count);
    }

private:
    Context& mContext;
};
}
