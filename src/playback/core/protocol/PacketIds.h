#pragma once

#include <cstdint>

namespace playback::core::protocol {

namespace PacketIds {

inline constexpr uint16_t Disconnect                              = 5;
inline constexpr uint16_t ResourcePacksInfo                       = 6;
inline constexpr uint16_t ResourcePackStack                       = 7;
inline constexpr uint16_t SetTime                                 = 10;
inline constexpr uint16_t StartGame                               = 11;
inline constexpr uint16_t AddPlayer                               = 12;
inline constexpr uint16_t AddActor                                = 13;
inline constexpr uint16_t RemoveActor                             = 14;
inline constexpr uint16_t AddItemActor                            = 15;
inline constexpr uint16_t ServerPlayerPostMovePosition            = 16;
inline constexpr uint16_t TakeItemActor                           = 17;
inline constexpr uint16_t MoveAbsoluteActor                       = 18;
inline constexpr uint16_t MovePlayer                              = 19;
inline constexpr uint16_t UpdateBlock                             = 21;
inline constexpr uint16_t LevelEvent                              = 25;
inline constexpr uint16_t ActorEvent                              = 27;
inline constexpr uint16_t PlayerEquipment                         = 31;
inline constexpr uint16_t MobArmorEquipment                       = 32;
inline constexpr uint16_t SetActorData                            = 39;
inline constexpr uint16_t SetActorMotion                          = 40;
inline constexpr uint16_t CraftingData                            = 52;
inline constexpr uint16_t FullChunkData                           = 58;
inline constexpr uint16_t ChangeDimension                         = 61;
inline constexpr uint16_t SetPlayerGameType                       = 62;
inline constexpr uint16_t PlayerList                              = 63;
inline constexpr uint16_t ChunkRadiusUpdated                      = 70;
inline constexpr uint16_t GameRulesChanged                        = 72;
inline constexpr uint16_t ShowCredits                             = 75;
inline constexpr uint16_t AvailableCommands                       = 76;
inline constexpr uint16_t Transfer                                = 85;
inline constexpr uint16_t ShowStoreOffer                          = 91;
inline constexpr uint16_t PlayerSkin                              = 93;
inline constexpr uint16_t ServerSettingsResponse                  = 103;
inline constexpr uint16_t ShowProfile                             = 104;
inline constexpr uint16_t SetDefaultGameType                      = 105;
inline constexpr uint16_t UpdateBlockSynced                       = 110;
inline constexpr uint16_t MoveDeltaActor                          = 111;
inline constexpr uint16_t UpdateSoftEnum                          = 114;
inline constexpr uint16_t AvailableActorIDList                    = 119;
inline constexpr uint16_t NetworkChunkPublisherUpdate             = 121;
inline constexpr uint16_t BiomeDefinitionList                     = 122;
inline constexpr uint16_t LevelSoundEvent                         = 123;
inline constexpr uint16_t CreativeContent                         = 145;
inline constexpr uint16_t CodeBuilderPacket                       = 150;
inline constexpr uint16_t CorrectPlayerMovePredictionPacket       = 161;
inline constexpr uint16_t ItemRegistryPacket                      = 162;
inline constexpr uint16_t SyncActorProperty                       = 165;
inline constexpr uint16_t NpcDialoguePacket                       = 169;
inline constexpr uint16_t UpdateSubChunkBlocks                    = 172;
inline constexpr uint16_t SubChunkPacket                          = 174;
inline constexpr uint16_t SubChunkRequestPacket                   = 175;
inline constexpr uint16_t DimensionDataPacket                     = 180;
inline constexpr uint16_t FeatureRegistryPacket                   = 191;
inline constexpr uint16_t CustomRuntimePacket                     = 201;
inline constexpr uint16_t RequestNetworkSettings                  = 193;
inline constexpr uint16_t PlayerClientInputPermissions            = 196;
inline constexpr uint16_t CameraPresets                           = 198;
inline constexpr uint16_t CameraInstruction                       = 300;
inline constexpr uint16_t CompressedBiomeDefinitionListDeprecated = 301;
inline constexpr uint16_t TrimData                                = 302;
inline constexpr uint16_t OpenSign                                = 303;
inline constexpr uint16_t CameraAimAssist                         = 316;
inline constexpr uint16_t CameraAimAssistPresets                  = 320;
inline constexpr uint16_t ClientCameraAimAssist                   = 321;
inline constexpr uint16_t PlayerVideoCapturePacket                = 324;
inline constexpr uint16_t ClientboundControlSchemeSetPacket       = 327;
inline constexpr uint16_t ClientboundDataDrivenUIShowScreen       = 333;
inline constexpr uint16_t ClientboundDataDrivenUICloseScreen      = 334;
inline constexpr uint16_t VoxelShapesPacket                       = 337;
inline constexpr uint16_t CameraSpline                            = 338;
inline constexpr uint16_t CameraAimAssistActorPriority            = 339;

} // namespace PacketIds

// Plain booleans only: callers translate their own session and transport state into this.
struct ReplayPacketIsolationContext {
    bool replayActive{false};
    bool worldJoined{false};
    bool dimensionTransitionPending{false};
    bool injected{false};
    // True only for the loader registration handshake inside a custom runtime packet.
    bool customRuntimeRegistration{false};
    bool recordedItemRegistryAvailable{false};
    bool filterMovementPackets{true};
    bool dropLocalServerWorldPackets{false};
};

enum class ReplayPacketIsolation : uint8_t {
    Forward,
    Drop,
    ReplaceWithRecorded,
};

[[nodiscard]] constexpr bool isNativeServerPacketReplacedByReplay(uint16_t id) noexcept {
    switch (id) {
    case PacketIds::FullChunkData:
    case PacketIds::SubChunkPacket:
    case PacketIds::SetTime:
    case PacketIds::AddActor:
    case PacketIds::AddItemActor:
    case PacketIds::AddPlayer:
    case PacketIds::RemoveActor:
    case PacketIds::MoveAbsoluteActor:
    case PacketIds::MoveDeltaActor:
    case PacketIds::SetActorData:
    case PacketIds::SetActorMotion:
    case PacketIds::LevelEvent:
    case PacketIds::GameRulesChanged:
        return true;
    default:
        return false;
    }
}

// One decision for every native server packet observed while a replay can be running. Movement corrections stay
// dropped through a dimension change when movement filtering is enabled, while the move itself is kept until the
// replay world has joined and during that change so the client can finish the transition. Local server world packets
// are dropped only when the caller asks for full world-packet suppression rather than delegating to downstream hooks.
[[nodiscard]] constexpr ReplayPacketIsolation
decideReplayPacketIsolation(ReplayPacketIsolationContext const& context, uint16_t id) noexcept {
    if (!context.replayActive || context.injected) return ReplayPacketIsolation::Forward;
    if (id == PacketIds::ItemRegistryPacket) {
        return context.recordedItemRegistryAvailable ? ReplayPacketIsolation::ReplaceWithRecorded
                                                     : ReplayPacketIsolation::Forward;
    }
    if (id == PacketIds::CustomRuntimePacket) {
        if (context.worldJoined && !context.customRuntimeRegistration) return ReplayPacketIsolation::Drop;
        return ReplayPacketIsolation::Forward;
    }
    if (id == PacketIds::CorrectPlayerMovePredictionPacket) {
        return context.filterMovementPackets ? ReplayPacketIsolation::Drop : ReplayPacketIsolation::Forward;
    }
    if (id == PacketIds::MovePlayer) {
        if (context.filterMovementPackets && context.worldJoined && !context.dimensionTransitionPending) {
            return ReplayPacketIsolation::Drop;
        }
        return ReplayPacketIsolation::Forward;
    }
    if (context.dropLocalServerWorldPackets && isNativeServerPacketReplacedByReplay(id)) {
        return ReplayPacketIsolation::Drop;
    }
    return ReplayPacketIsolation::Forward;
}

[[nodiscard]] constexpr bool shouldDropNativeServerPacketDuringReplay(uint16_t id) noexcept {
    return id == PacketIds::MovePlayer || id == PacketIds::CorrectPlayerMovePredictionPacket
        || isNativeServerPacketReplacedByReplay(id);
}

[[nodiscard]] constexpr bool shouldDropClientToServerPacketDuringReplay(uint16_t id) noexcept {
    return id == PacketIds::SubChunkRequestPacket;
}

} // namespace playback::core::protocol
