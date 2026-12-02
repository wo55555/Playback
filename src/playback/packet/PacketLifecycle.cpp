#include "PacketLifecycle.h"

#include "playback/generated/SdkExports.h"
#include "playback/packet/CustomPacketFilter.h"

#if PLAYBACK_SDK_HAS_LL_MAKE_PACKET_RUNTIME_ID
#include "ll/api/network/packet/Packet.h"
#else
#include "ll/api/utils/HashUtils.h"
#endif

#include "mc/network/MinecraftPacketIds.h"

#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>
#include <utility>

namespace playback::packet {

namespace {

#if PLAYBACK_SDK_HAS_LL_MAKE_PACKET_RUNTIME_ID
static_assert(
    hashCustomPacketId("levilamina:register", 0) == ll::network::makePacketRuntimeId("levilamina:register", 0)
);
static_assert(hashCustomPacketId("compat:test", 3) == ll::network::makePacketRuntimeId("compat:test", 3));
#else
static_assert(hashCustomPacketId("levilamina:register", 0) == ll::hash_utils::doHash("levilamina:register"));
static_assert(
    hashCustomPacketId("compat:test", 3)
    == static_cast<uint64_t>(
        ll::hash_utils::HashCombiner{ll::hash_utils::doHash("compat:test")}.add(uint32_t{3}).hash()
    )
);
#endif

struct IgnoredCustomPacketState {
    std::shared_mutex            mutex;
    std::unordered_set<uint64_t> runtimeIds;
};

IgnoredCustomPacketState& ignoredCustomPacketState() {
    static IgnoredCustomPacketState state;
    return state;
}

} // namespace

PacketLifecycleSemantics describePacketLifecycle(MinecraftPacketIds packetId) {
    switch (packetId) {
    case MinecraftPacketIds::MoveAbsoluteActor:
    case MinecraftPacketIds::MoveDeltaActor:
    case MinecraftPacketIds::MovePlayer:
    case MinecraftPacketIds::NetworkChunkPublisherUpdate:
    case MinecraftPacketIds::ChunkRadiusUpdated:
    // The recording player's own movement authority: in a replay the local player is the free camera, which an input
    // lock (/inputpermission, cutscene add-ons), camera command, or game-mode override would freeze or break.
    case MinecraftPacketIds::PlayerClientInputPermissions:
    case MinecraftPacketIds::CorrectPlayerMovePredictionPacket:
    case MinecraftPacketIds::ServerPlayerPostMovePosition:
    case MinecraftPacketIds::CameraInstruction:
    case MinecraftPacketIds::CameraAimAssist:
    case MinecraftPacketIds::ClientCameraAimAssist:
    case MinecraftPacketIds::ClientboundControlSchemeSetPacket:
    case MinecraftPacketIds::SetPlayerGameType:
    case MinecraftPacketIds::SetDefaultGameType:
    case MinecraftPacketIds::PlayerVideoCapturePacket:
    // Session transitions and screens the server opens for the recording player to answer. A replay can neither answer
    // nor close them, and an open one keeps the input from the free camera. Forms are previewed instead, with the close
    // the recorder adds.
    case MinecraftPacketIds::Disconnect:
    case MinecraftPacketIds::Transfer:
    case MinecraftPacketIds::ShowCredits:
    case MinecraftPacketIds::CodeBuilderPacket:
    case MinecraftPacketIds::ServerSettingsResponse:
    case MinecraftPacketIds::ClientboundDataDrivenUIShowScreen:
    case MinecraftPacketIds::ClientboundDataDrivenUICloseScreen:
    case MinecraftPacketIds::NpcDialoguePacket:
    case MinecraftPacketIds::OpenSign:
    case MinecraftPacketIds::ShowStoreOffer:
    case MinecraftPacketIds::ShowProfile:
        return {PacketLifecycle::Ignore};

    case MinecraftPacketIds::ResourcePacksInfo:
        return {PacketLifecycle::PreWorldHandshake, false, true};
    case MinecraftPacketIds::ResourcePackStack:
    // Recorded for mBlockProperties; the local world keeps its own StartGame, so this is stored and never replayed.
    case MinecraftPacketIds::StartGame:
        return {PacketLifecycle::PreWorldHandshake};

    case MinecraftPacketIds::AvailableCommands:
        return {PacketLifecycle::SnapshotLatest, true, false, MinecraftPacketIds::UpdateSoftEnum};
    case MinecraftPacketIds::AvailableActorIDList:
    case MinecraftPacketIds::BiomeDefinitionList:
    case MinecraftPacketIds::CreativeContent:
    case MinecraftPacketIds::ItemRegistryPacket:
    case MinecraftPacketIds::DimensionDataPacket:
    case MinecraftPacketIds::FeatureRegistryPacket:
    case MinecraftPacketIds::CameraPresets:
    case MinecraftPacketIds::CompressedBiomeDefinitionListDeprecated:
    case MinecraftPacketIds::TrimData:
    case MinecraftPacketIds::VoxelShapesPacket:
    case MinecraftPacketIds::CameraSpline:
    case MinecraftPacketIds::CameraAimAssistActorPriority:
        return {PacketLifecycle::SnapshotLatest};

    case MinecraftPacketIds::SyncActorProperty:
    case MinecraftPacketIds::CraftingData:
    case MinecraftPacketIds::UpdateSoftEnum:
    case MinecraftPacketIds::CameraAimAssistPresets:
        return {PacketLifecycle::SnapshotSequence};

    default:
        // Unlisted packet IDs are ordinary timeline packets. The switch only describes lifecycle exceptions.
        return {};
    }
}

bool isLeviLaminaRegisterPacket(std::string_view payload) noexcept {
    constexpr auto registerRuntimeId = hashCustomPacketId("levilamina:register", 0);
    auto const     runtimeId         = extractRuntimePacketId(payload);
    return runtimeId && *runtimeId == registerRuntimeId;
}

void setIgnoredCustomPackets(std::vector<std::string> const& specs) {
    std::unordered_set<uint64_t> parsed;
    parsed.reserve(specs.size());
    for (auto const& spec : specs) {
        if (auto const runtimeId = parseCustomPacketRuntimeId(spec)) {
            parsed.insert(*runtimeId);
        }
    }
    auto&            state = ignoredCustomPacketState();
    std::unique_lock lock(state.mutex);
    state.runtimeIds = std::move(parsed);
}

bool isIgnoredCustomPacket(std::string_view payload) noexcept {
    auto const runtimeId = extractRuntimePacketId(payload);
    if (!runtimeId) return false;
    auto&            state = ignoredCustomPacketState();
    std::shared_lock lock(state.mutex);
    return state.runtimeIds.contains(*runtimeId);
}

} // namespace playback::packet
