#pragma once
#include "playback/game/System.h"

namespace playback::game {
struct SessionState {
    WorldGuard guard{};
    bool inWorld{}, worldReady{}, networkReady{}, inServer{};
    bool loadingScreenVisible{}, waitingForDimensionAck{}, playerAvailable{}, clientAvailable{};
    bool readyToRender{}, leaveDone{}, localIdentityTrusted{}, screenOpen{}, replayPreview{};
    std::uint64_t connectionId{};
    std::int64_t localActorId{};
    std::uint64_t localRuntimeId{};
    std::optional<UuidBytes> localPlayerUuid;
    std::int32_t gameType{}, localViewSampleRate{};
    std::string worldName, levelId, screenName;
};
struct TickSample {
    std::uint64_t tickIndex{};
    double deltaSeconds{};
    std::int64_t steadyTimeNs{};
    WorldGuard guard{};
    std::optional<std::uint64_t> offlineTick;
};
struct ClientUpdateSample { std::int64_t steadyTimeNs{}; WorldGuard guard{}; };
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
struct SimulationMode {
    bool isolated{}, joined{}, suppressServerSubTick{}, paused{}, levelPaused{};
    bool exportTimeline{}, gateClientTicks{};
    float timeScale{1.f};
    std::optional<std::uint64_t> grantTick;
};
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
[[nodiscard]] Status setSimulationMode(Context&, SimulationMode const&);
[[nodiscard]] Result<Ticket> postToGameThread(Context&, WorldGuard, std::function<void()> task,
                                              std::function<void(TaskOutcome)> completion);
[[nodiscard]] CapabilityBits capabilityBits(Context&) noexcept;
[[nodiscard]] CapabilitySnapshot capabilities(Context&);
[[nodiscard]] SessionState sessionState(Context&);
// Core checks identity availability, serialization mode and payload before dispatch.
[[nodiscard]] LocalPlayerRemapResult remapLocalPlayerPacket(
    Context&                     ctx,
    std::uint16_t                packetId,
    std::string_view             payload,
    LocalPlayerRemapSpec const&  spec,
    std::optional<std::uint32_t> serializationMode = std::nullopt
);
}
}
