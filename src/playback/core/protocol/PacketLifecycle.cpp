#include "PacketLifecycle.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/CustomPacketFilter.h"

#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>
#include <utility>

namespace playback::packet {

namespace {

struct IgnoredCustomPacketState {
    std::shared_mutex            mutex;
    std::unordered_set<uint64_t> runtimeIds;
};

IgnoredCustomPacketState& ignoredCustomPacketState() {
    static IgnoredCustomPacketState state;
    return state;
}

} // namespace

PacketLifecycleSemantics describePacketLifecycle(uint16_t packetId) noexcept {
    using namespace playback::core::protocol::PacketIds;

    switch (packetId) {
    case MoveAbsoluteActor:
    case MoveDeltaActor:
    case MovePlayer:
    case NetworkChunkPublisherUpdate:
    case ChunkRadiusUpdated:
    // The recording player's own movement authority: in a replay the local player is the free camera, which an input
    // lock (/inputpermission, cutscene add-ons), camera command, or game-mode override would freeze or break.
    case PlayerClientInputPermissions:
    case CorrectPlayerMovePredictionPacket:
    case ServerPlayerPostMovePosition:
    case CameraInstruction:
    case CameraAimAssist:
    case ClientCameraAimAssist:
    case ClientboundControlSchemeSetPacket:
    case SetPlayerGameType:
    case SetDefaultGameType:
    case PlayerVideoCapturePacket:
    // Session transitions and screens the server opens for the recording player to answer. A replay can neither answer
    // nor close them, and an open one keeps the input from the free camera. Forms are previewed instead, with the close
    // the recorder adds.
    case Disconnect:
    case Transfer:
    case ShowCredits:
    case CodeBuilderPacket:
    case ServerSettingsResponse:
    case ClientboundDataDrivenUIShowScreen:
    case ClientboundDataDrivenUICloseScreen:
    case NpcDialoguePacket:
    case OpenSign:
    case ShowStoreOffer:
    case ShowProfile:
        return {PacketLifecycle::Ignore};

    case ResourcePacksInfo:
        return {PacketLifecycle::PreWorldHandshake, false, true};
    case ResourcePackStack:
    // Recorded for mBlockProperties; the local world keeps its own StartGame, so this is stored and never replayed.
    case StartGame:
        return {PacketLifecycle::PreWorldHandshake};

    case AvailableCommands:
        return {PacketLifecycle::SnapshotLatest, true, false, UpdateSoftEnum};
    case AvailableActorIDList:
    case BiomeDefinitionList:
    case CreativeContent:
    case ItemRegistryPacket:
    case DimensionDataPacket:
    case FeatureRegistryPacket:
    case CameraPresets:
    case CompressedBiomeDefinitionListDeprecated:
    case TrimData:
    case VoxelShapesPacket:
    case CameraSpline:
    case CameraAimAssistActorPriority:
        return {PacketLifecycle::SnapshotLatest};

    case SyncActorProperty:
    case CraftingData:
    case UpdateSoftEnum:
    case CameraAimAssistPresets:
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
