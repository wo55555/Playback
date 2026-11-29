#include "PacketLifecycle.h"

#include "playback/generated/SdkExports.h"
#include "playback/packet/CustomPacketFilter.h"

#if PLAYBACK_SDK_HAS_LL_MAKE_PACKET_RUNTIME_ID
#include "ll/api/network/packet/Packet.h"
#else
#include "ll/api/utils/HashUtils.h"
#endif

#include "mc/network/MinecraftPacketIds.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>
#include <utility>

namespace playback::packet {

namespace {

struct PacketLifecycleEntry {
    MinecraftPacketIds       packetId;
    PacketLifecycleSemantics semantics;
};

// Unlisted packet IDs are ordinary timeline packets. The table only describes lifecycle exceptions.
constexpr auto PacketLifecycleTable = std::to_array<PacketLifecycleEntry>({
    {MinecraftPacketIds::MoveAbsoluteActor,                       {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::MoveDeltaActor,                          {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::MovePlayer,                              {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::NetworkChunkPublisherUpdate,             {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::ChunkRadiusUpdated,                      {PacketLifecycle::Ignore}                        },
    // The recording player's own movement authority: in a replay the local player is the free camera, which an input
    // lock (/inputpermission, cutscene add-ons), camera command, or game-mode override would freeze or break.
    {MinecraftPacketIds::PlayerClientInputPermissions,            {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::CorrectPlayerMovePredictionPacket,       {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::ServerPlayerPostMovePosition,            {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::CameraInstruction,                       {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::CameraAimAssist,                         {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::ClientCameraAimAssist,                   {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::ClientboundControlSchemeSetPacket,       {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::SetPlayerGameType,                       {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::SetDefaultGameType,                      {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::PlayerVideoCapturePacket,                {PacketLifecycle::Ignore}                        },
    // Session transitions and screens the server opens for the recording player to answer. A replay can neither answer
    // nor close them, and an open one keeps the input from the free camera. Forms are previewed instead, with the close
    // the recorder adds.
    {MinecraftPacketIds::Disconnect,                              {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::Transfer,                                {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::ShowCredits,                             {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::CodeBuilderPacket,                       {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::ServerSettingsResponse,                  {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::ClientboundDataDrivenUIShowScreen,       {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::ClientboundDataDrivenUICloseScreen,      {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::NpcDialoguePacket,                       {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::OpenSign,                                {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::ShowStoreOffer,                          {PacketLifecycle::Ignore}                        },
    {MinecraftPacketIds::ShowProfile,                             {PacketLifecycle::Ignore}                        },

    {MinecraftPacketIds::ResourcePacksInfo,                       {PacketLifecycle::PreWorldHandshake, false, true}},
    {MinecraftPacketIds::ResourcePackStack,                       {PacketLifecycle::PreWorldHandshake}             },
    // Recorded for mBlockProperties; the local world keeps its own StartGame, so this is stored and never replayed.
    {MinecraftPacketIds::StartGame,                               {PacketLifecycle::PreWorldHandshake}             },

    {MinecraftPacketIds::AvailableActorIDList,                    {PacketLifecycle::SnapshotLatest}                },
    {MinecraftPacketIds::BiomeDefinitionList,                     {PacketLifecycle::SnapshotLatest}                },
    {MinecraftPacketIds::CreativeContent,                         {PacketLifecycle::SnapshotLatest}                },
    {MinecraftPacketIds::AvailableCommands,
     {PacketLifecycle::SnapshotLatest, true, false, MinecraftPacketIds::UpdateSoftEnum}                            },
    {MinecraftPacketIds::ItemRegistryPacket,                      {PacketLifecycle::SnapshotLatest}                },
    {MinecraftPacketIds::DimensionDataPacket,                     {PacketLifecycle::SnapshotLatest}                },
    {MinecraftPacketIds::FeatureRegistryPacket,                   {PacketLifecycle::SnapshotLatest}                },
    {MinecraftPacketIds::CameraPresets,                           {PacketLifecycle::SnapshotLatest}                },
    {MinecraftPacketIds::CompressedBiomeDefinitionListDeprecated, {PacketLifecycle::SnapshotLatest}                },
    {MinecraftPacketIds::TrimData,                                {PacketLifecycle::SnapshotLatest}                },
    {MinecraftPacketIds::VoxelShapesPacket,                       {PacketLifecycle::SnapshotLatest}                },
    {MinecraftPacketIds::CameraSpline,                            {PacketLifecycle::SnapshotLatest}                },
    {MinecraftPacketIds::CameraAimAssistActorPriority,            {PacketLifecycle::SnapshotLatest}                },

    {MinecraftPacketIds::SyncActorProperty,                       {PacketLifecycle::SnapshotSequence}              },
    {MinecraftPacketIds::CraftingData,                            {PacketLifecycle::SnapshotSequence}              },
    {MinecraftPacketIds::UpdateSoftEnum,                          {PacketLifecycle::SnapshotSequence}              },
    {MinecraftPacketIds::CameraAimAssistPresets,                  {PacketLifecycle::SnapshotSequence}              },
});

consteval bool hasUniquePacketIds() {
    for (std::size_t left = 0; left < PacketLifecycleTable.size(); ++left) {
        for (std::size_t right = left + 1; right < PacketLifecycleTable.size(); ++right) {
            if (PacketLifecycleTable[left].packetId == PacketLifecycleTable[right].packetId) return false;
        }
    }
    return true;
}

static_assert(hasUniquePacketIds(), "Packet lifecycle table contains duplicate packet IDs");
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
    for (auto const& entry : PacketLifecycleTable) {
        if (entry.packetId == packetId) return entry.semantics;
    }
    return {};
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
