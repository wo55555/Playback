#pragma once

// Phase 1 native Minecraft packet field offsets for the Android runtime.
// Every int32_t offset defaults to -1 (unresolved). A layout is usable only when
// hasPhase1PacketLayouts() is true. This header does not read process memory.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace playback::platform::android {

// Resolved ARM64 field offsets for the eight Phase 1 packet groups.
// Cereal SubChunk engaged offsets and PlayerList variant tags are branch-only.
// levelChunkClientReqLimitWidth is a byte width, not an unresolved-offset sentinel.
struct AndroidPacketAnchors {
    // SubChunkPacket (174)
    bool    subChunkIsCerealLayout        = false;
    int32_t subChunkCacheEnabledOff       = -1;
    int32_t subChunkDimOff                = -1;
    int32_t subChunkDataVecOff            = -1;
    int32_t subChunkCenterPosOff          = -1;
    int32_t subChunkEntryStride           = -1;
    int32_t subChunkEntryPosOff           = -1;
    int32_t subChunkEntryResultOff        = -1;
    int32_t subChunkEntryDataStrOff       = -1;
    int32_t subChunkEntryDataEngagedOff   = -1;
    int32_t subChunkEntryHmTypeOff        = -1;
    int32_t subChunkEntryHmDataOff        = -1;
    int32_t subChunkEntryHmEngagedOff     = -1;
    int32_t subChunkEntryRhmTypeOff       = -1;
    int32_t subChunkEntryRhmDataOff       = -1;
    int32_t subChunkEntryRhmEngagedOff    = -1;
    int32_t subChunkEntryBlobIdOff        = -1;
    int32_t subChunkEntryBlobEngagedOff   = -1;

    // SubChunkRequestPacket (175)
    int32_t subChunkReqDimOff        = -1;
    int32_t subChunkReqOffsetsVecOff = -1;
    int32_t subChunkReqCenterPosOff  = -1;

    // LevelChunkPacket (58)
    int32_t levelChunkPosXOff                  = -1;
    int32_t levelChunkDimOff                   = -1;
    int32_t levelChunkSubChunksCountOff        = -1;
    int32_t levelChunkClientNeedsSubchunksOff  = -1;
    int32_t levelChunkClientReqLimitOff        = -1;
    int32_t levelChunkClientReqLimitHasValOff  = -1;
    int32_t levelChunkClientReqLimitWidth      = 0;
    int32_t levelChunkCacheEnabledOff          = -1;
    int32_t levelChunkSerializedOff            = -1;

    // MovePlayerPacket (19). movePlayerTeleportHasValueOff is optional.
    int32_t movePlayerRuntimeIdOff          = -1;
    int32_t movePlayerPosOff                = -1;
    int32_t movePlayerRotOff                = -1;
    int32_t movePlayerHeadYawOff            = -1;
    int32_t movePlayerModeOff               = -1;
    int32_t movePlayerOnGroundOff           = -1;
    int32_t movePlayerTeleportCauseOff      = -1;
    int32_t movePlayerTeleportEntityTypeOff = -1;
    int32_t movePlayerTeleportHasValueOff   = -1;
    int32_t movePlayerTickOff               = -1;

    // MoveActorAbsolutePacket (18). moveActorAbsRotBodyYOff is optional.
    int32_t moveActorAbsRuntimeIdOff = -1;
    int32_t moveActorAbsHeaderOff    = -1;
    int32_t moveActorAbsPosOff       = -1;
    int32_t moveActorAbsRotXOff      = -1;
    int32_t moveActorAbsRotYOff      = -1;
    int32_t moveActorAbsRotHeadYOff  = -1;
    int32_t moveActorAbsRotBodyYOff  = -1;

    // StartGamePacket (11) + LevelSettings + GameRules
    int32_t startGameSettingsOff             = -1;
    int32_t startGameEntityIdOff             = -1;
    int32_t startGameRuntimeIdOff            = -1;
    int32_t startGamePlayerGameTypeOff       = -1;
    int32_t startGamePosOff                  = -1;
    int32_t startGameRotOff                  = -1;
    int32_t levelSettingsDayCycleStopTimeOff = -1;
    int32_t levelSettingsRainLevelOff        = -1;
    int32_t levelSettingsLightningLevelOff   = -1;
    int32_t levelSettingsGameRulesOff        = -1;
    int32_t gameRulesVecOff                  = -1;
    int32_t gameRuleStride                   = -1;
    int32_t gameRuleEnabledOff               = -1;
    int32_t gameRuleTypeOff                  = -1;
    int32_t gameRuleValueOff                 = -1;
    int32_t gameRuleNameOff                  = -1;

    // AddPlayerPacket (12)
    int32_t addPlayerUuidOff           = -1;
    int32_t addPlayerNameOff           = -1;
    int32_t addPlayerRuntimeIdOff      = -1;
    int32_t addPlayerPosOff            = -1;
    int32_t addPlayerRotOff            = -1;
    int32_t addPlayerHeadYawOff        = -1;
    int32_t addPlayerGameTypeOff       = -1;
    int32_t addPlayerTargetUniqueIdOff = -1;

    // PlayerListPacket (63). Variant and legacy layouts check different fields.
    bool    playerListIsVariantLayout  = false;
    int32_t playerListEntriesVecOff    = -1;
    int32_t playerListEntryStride      = -1;
    int32_t playerListActionOff        = -1;
    int32_t playerListVariantTagOff    = -1;
    int32_t playerListVariantAddTag    = -1;
    int32_t playerListVariantRemoveTag = -1;
    int32_t playerListAddUuidOff       = -1;
    int32_t playerListAddUniqueIdOff   = -1;
    int32_t playerListAddNameOff       = -1;
    int32_t playerListRemoveUuidOff    = -1;

    // Cereal requires the four engaged offsets. Legacy ignores them.
    [[nodiscard]] inline bool hasSubChunkPacketLayout() const noexcept {
        bool const common = allResolved(
            subChunkCacheEnabledOff,
            subChunkDimOff,
            subChunkDataVecOff,
            subChunkCenterPosOff,
            subChunkEntryStride,
            subChunkEntryPosOff,
            subChunkEntryResultOff,
            subChunkEntryDataStrOff,
            subChunkEntryHmTypeOff,
            subChunkEntryHmDataOff,
            subChunkEntryRhmTypeOff,
            subChunkEntryRhmDataOff,
            subChunkEntryBlobIdOff
        );
        if (!common) return false;
        if (!subChunkIsCerealLayout) return true;
        return allResolved(
            subChunkEntryDataEngagedOff,
            subChunkEntryHmEngagedOff,
            subChunkEntryRhmEngagedOff,
            subChunkEntryBlobEngagedOff
        );
    }

    [[nodiscard]] inline bool hasSubChunkRequestPacketLayout() const noexcept {
        return allResolved(subChunkReqDimOff, subChunkReqOffsetsVecOff, subChunkReqCenterPosOff);
    }

    // Needs-subchunks or request-limit-has-value. Limit offset and width are not gates.
    [[nodiscard]] inline bool hasLevelChunkPacketLayout() const noexcept {
        bool const core = allResolved(
            levelChunkPosXOff,
            levelChunkDimOff,
            levelChunkSubChunksCountOff,
            levelChunkCacheEnabledOff,
            levelChunkSerializedOff
        );
        bool const clientRequest = levelChunkClientNeedsSubchunksOff >= 0
                                || levelChunkClientReqLimitHasValOff >= 0;
        return core && clientRequest;
    }

    // movePlayerTeleportHasValueOff stays optional for older layouts.
    [[nodiscard]] inline bool hasMovePlayerPacketLayout() const noexcept {
        return allResolved(
            movePlayerRuntimeIdOff,
            movePlayerPosOff,
            movePlayerRotOff,
            movePlayerHeadYawOff,
            movePlayerModeOff,
            movePlayerOnGroundOff,
            movePlayerTeleportCauseOff,
            movePlayerTeleportEntityTypeOff,
            movePlayerTickOff
        );
    }

    // moveActorAbsRotBodyYOff stays optional for older layouts.
    [[nodiscard]] inline bool hasMoveActorAbsolutePacketLayout() const noexcept {
        return allResolved(
            moveActorAbsRuntimeIdOff,
            moveActorAbsHeaderOff,
            moveActorAbsPosOff,
            moveActorAbsRotXOff,
            moveActorAbsRotYOff,
            moveActorAbsRotHeadYOff
        );
    }

    [[nodiscard]] inline bool hasStartGamePacketLayout() const noexcept {
        return allResolved(
            startGameSettingsOff,
            startGameEntityIdOff,
            startGameRuntimeIdOff,
            startGamePlayerGameTypeOff,
            startGamePosOff,
            startGameRotOff,
            levelSettingsDayCycleStopTimeOff,
            levelSettingsRainLevelOff,
            levelSettingsLightningLevelOff,
            levelSettingsGameRulesOff,
            gameRulesVecOff,
            gameRuleStride,
            gameRuleEnabledOff,
            gameRuleTypeOff,
            gameRuleValueOff,
            gameRuleNameOff
        );
    }

    [[nodiscard]] inline bool hasAddPlayerPacketLayout() const noexcept {
        return allResolved(
            addPlayerUuidOff,
            addPlayerNameOff,
            addPlayerRuntimeIdOff,
            addPlayerPosOff,
            addPlayerRotOff,
            addPlayerHeadYawOff,
            addPlayerGameTypeOff,
            addPlayerTargetUniqueIdOff
        );
    }

    // Variant layouts key off the tag. Legacy layouts key off the action field.
    [[nodiscard]] inline bool hasPlayerListPacketLayout() const noexcept {
        bool const entries = allResolved(
            playerListEntriesVecOff,
            playerListEntryStride,
            playerListAddUuidOff,
            playerListAddUniqueIdOff,
            playerListAddNameOff,
            playerListRemoveUuidOff
        );
        if (!entries) return false;
        if (playerListIsVariantLayout) {
            return allResolved(playerListVariantTagOff, playerListVariantAddTag, playerListVariantRemoveTag);
        }
        return playerListActionOff >= 0;
    }

    [[nodiscard]] inline bool hasPhase1PacketLayouts() const noexcept {
        return hasSubChunkPacketLayout() && hasSubChunkRequestPacketLayout() && hasLevelChunkPacketLayout()
            && hasMovePlayerPacketLayout() && hasMoveActorAbsolutePacketLayout() && hasStartGamePacketLayout()
            && hasAddPlayerPacketLayout() && hasPlayerListPacketLayout();
    }

    // Packet group names whose layout predicates failed, in Phase 1 order.
    [[nodiscard]] std::vector<std::string_view> missingPhase1Groups() const {
        std::vector<std::string_view> missing;
        missing.reserve(8);
        if (!hasSubChunkPacketLayout()) missing.emplace_back("SubChunkPacket");
        if (!hasSubChunkRequestPacketLayout()) missing.emplace_back("SubChunkRequestPacket");
        if (!hasLevelChunkPacketLayout()) missing.emplace_back("LevelChunkPacket");
        if (!hasMovePlayerPacketLayout()) missing.emplace_back("MovePlayerPacket");
        if (!hasMoveActorAbsolutePacketLayout()) missing.emplace_back("MoveActorAbsolutePacket");
        if (!hasStartGamePacketLayout()) missing.emplace_back("StartGamePacket");
        if (!hasAddPlayerPacketLayout()) missing.emplace_back("AddPlayerPacket");
        if (!hasPlayerListPacketLayout()) missing.emplace_back("PlayerListPacket");
        return missing;
    }

private:
    [[nodiscard]] static constexpr bool resolved(int32_t offset) noexcept { return offset >= 0; }

    template <typename... Offsets>
    [[nodiscard]] static constexpr bool allResolved(Offsets... offsets) noexcept {
        return (resolved(offsets) && ...);
    }
};

} // namespace playback::platform::android
