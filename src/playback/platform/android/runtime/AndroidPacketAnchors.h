#pragma once

// Phase 1 and Phase 2 native Minecraft packet field offsets for the Android runtime.
// Every int32_t offset defaults to -1 (unresolved). A phase is usable only when its
// hasPhase*PacketLayouts() predicate is true. This header does not read process memory.

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace playback::platform::android {

// Resolved ARM64 field offsets for eight Phase 1 and twelve Phase 2 packet groups.
// Cereal SubChunk engaged offsets, PlayerList variant tags, and the GameRule default
// ctor are branch-only. levelChunkClientReqLimitWidth is a byte width, not a sentinel.
struct AndroidPacketAnchors {
    // SubChunkPacket (174)
    bool    subChunkIsCerealLayout      = false;
    int32_t subChunkCacheEnabledOff     = -1;
    int32_t subChunkDimOff              = -1;
    int32_t subChunkDataVecOff          = -1;
    int32_t subChunkCenterPosOff        = -1;
    int32_t subChunkEntryStride         = -1;
    int32_t subChunkEntryPosOff         = -1;
    int32_t subChunkEntryResultOff      = -1;
    int32_t subChunkEntryDataStrOff     = -1;
    int32_t subChunkEntryDataEngagedOff = -1;
    int32_t subChunkEntryHmTypeOff      = -1;
    int32_t subChunkEntryHmDataOff      = -1;
    int32_t subChunkEntryHmEngagedOff   = -1;
    int32_t subChunkEntryRhmTypeOff     = -1;
    int32_t subChunkEntryRhmDataOff     = -1;
    int32_t subChunkEntryRhmEngagedOff  = -1;
    int32_t subChunkEntryBlobIdOff      = -1;
    int32_t subChunkEntryBlobEngagedOff = -1;

    // SubChunkRequestPacket (175)
    int32_t subChunkReqDimOff        = -1;
    int32_t subChunkReqOffsetsVecOff = -1;
    int32_t subChunkReqCenterPosOff  = -1;

    // LevelChunkPacket (58)
    int32_t levelChunkPosXOff                 = -1;
    int32_t levelChunkDimOff                  = -1;
    int32_t levelChunkSubChunksCountOff       = -1;
    int32_t levelChunkClientNeedsSubchunksOff = -1;
    int32_t levelChunkClientReqLimitOff       = -1;
    int32_t levelChunkClientReqLimitHasValOff = -1;
    int32_t levelChunkClientReqLimitWidth     = 0;
    int32_t levelChunkCacheEnabledOff         = -1;
    int32_t levelChunkSerializedOff           = -1;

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
    int32_t startGameSettingsOff                      = -1;
    int32_t startGameEntityIdOff                      = -1;
    int32_t startGameRuntimeIdOff                     = -1;
    int32_t startGamePlayerGameTypeOff                = -1;
    int32_t startGamePosOff                           = -1;
    int32_t startGameRotOff                           = -1;
    int32_t startGameLevelIdOff                       = -1;
    int32_t startGameLevelNameOff                     = -1;
    int32_t levelSettingsSeedOff                      = -1;
    int32_t levelSettingsGameTypeOff                  = -1;
    int32_t levelSettingsForceGameTypeOff             = -1;
    int32_t levelSettingsGeneratorOff                 = -1;
    int32_t levelSettingsImmutableWorldOff            = -1;
    int32_t levelSettingsMultiplayerIntentOff         = -1;
    int32_t levelSettingsLanBroadcastIntentOff        = -1;
    int32_t levelSettingsDaylightCycleOff             = -1;
    int32_t levelSettingsDisablePlayerInteractionsOff = -1;
    int32_t levelSettingsDefaultSpawnOff              = -1;
    int32_t levelSettingsDayCycleStopTimeOff          = -1;
    int32_t levelSettingsRainLevelOff                 = -1;
    int32_t levelSettingsLightningLevelOff            = -1;
    int32_t levelSettingsGameRulesOff                 = -1;
    int32_t gameRulesVecOff                           = -1;
    int32_t gameRuleStride                            = -1;
    int32_t gameRuleEnabledOff                        = -1;
    int32_t gameRuleTypeOff                           = -1;
    int32_t gameRuleValueOff                          = -1;
    int32_t gameRuleNameOff                           = -1;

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
    int32_t playerListAddSkinRefOff    = -1;

    // GameRulesChangedPacket (72). Shares GameRule stride/type/value/name with StartGame.
    // Owning rules need either a native constructor or its decoded inline stores.
    int32_t   gameRuleEditableOff       = -1;
    int32_t   gameRuleVariantTagOff     = -1;
    int32_t   gameRulesChangedVecOff    = -1;
    uintptr_t gameRuleDefaultCtorVa     = 0; // ELF VA offline, relocated VA at runtime
    int32_t   gameRuleInlineSentinelOff = -1;
    int32_t   gameRuleInlineFlagsOff    = -1;
    int32_t   gameRuleInlineConfigOff   = -1;
    uint64_t  gameRuleInlineConfigVal   = 0;
    bool      gameRuleNeedsDefaultCtor  = false;

    // SetTimePacket (10)
    int32_t setTimeTimeOff = -1;

    // LevelEventPacket (25)
    int32_t levelEventIdOff   = -1;
    int32_t levelEventPosOff  = -1;
    int32_t levelEventDataOff = -1;

    // AddActorPacket (13)
    int32_t addActorEntityIdOff  = -1;
    int32_t addActorRuntimeIdOff = -1;
    int32_t addActorTypeStrOff   = -1;
    int32_t addActorPosOff       = -1;
    int32_t addActorRotOff       = -1;
    int32_t addActorHeadYawOff   = -1;
    int32_t addActorBodyYawOff   = -1;

    // RemoveActorPacket (14)
    int32_t removeActorEntityIdOff = -1;

    // ChangeDimensionPacket (61)
    int32_t changeDimensionDimOff = -1;
    int32_t changeDimensionPosOff = -1;

    // PlayerActionPacket (36)
    int32_t playerActionActionOff    = -1;
    int32_t playerActionRuntimeIdOff = -1;

    // SetDisplayObjectivePacket (107)
    int32_t setDisplayObjSlotOff = -1;
    int32_t setDisplayObjNameOff = -1;

    // RemoveObjectivePacket (106)
    int32_t removeObjNameOff = -1;

    // ContainerOpenPacket (46)
    int32_t containerOpenIdOff       = -1;
    int32_t containerOpenTypeOff     = -1;
    int32_t containerOpenPosOff      = -1;
    int32_t containerOpenEntityIdOff = -1;

    // ContainerClosePacket (47)
    int32_t containerCloseIdOff              = -1;
    int32_t containerCloseTypeOff            = -1;
    int32_t containerCloseServerInitiatedOff = -1;

    // UpdateTradePacket (80)
    int32_t updateTradeContainerIdOff   = -1;
    int32_t updateTradeContainerTypeOff = -1;
    int32_t updateTradeSizeOff          = -1;
    int32_t updateTradeTraderTierOff    = -1;
    int32_t updateTradeEntityIdOff      = -1;
    int32_t updateTradeLastPlayerOff    = -1;

    // UpdateEquipPacket (81)
    int32_t updateEquipContainerIdOff   = -1;
    int32_t updateEquipContainerTypeOff = -1;
    int32_t updateEquipSizeOff          = -1;
    int32_t updateEquipEntityIdOff      = -1;

    // Remap core. Vector members are packet-relative, element members are entry-relative.
    int32_t addPlayerLinksVecOff             = -1;
    int32_t addPlayerPlatformOnlineIdOff     = -1;
    int32_t addPlayerDeviceIdOff             = -1;
    int32_t addActorLinksVecOff              = -1;
    int32_t actorLinkStride                  = -1;
    int32_t actorLinkAOff                    = -1;
    int32_t actorLinkBOff                    = -1;
    int32_t setActorLinkOff                  = -1;
    int32_t playerListAddXuidOff             = -1;
    int32_t playerListAddPlatformOnlineIdOff = -1;
    int32_t playerSkinUuidOff                = -1;
    int32_t playerSkinRefOff                 = -1;
    // Relative to the referenced SerializedSkinImpl.
    int32_t serializedSkinTrustedOff     = -1;
    int32_t serializedSkinPersonaOff     = -1;
    int32_t serializedSkinPrimaryUserOff = -1;

    bool    setScoreIsVariantLayout  = false;
    int32_t setScoreTypeOff          = -1;
    int32_t setScoreEntriesVecOff    = -1;
    int32_t setScoreEntryStride      = -1;
    int32_t setScoreIdentityTypeOff  = -1;
    int32_t setScorePlayerIdOff      = -1;
    int32_t setScoreEntityIdOff      = -1;
    int32_t setScoreVariantTagOff    = -1;
    int32_t setScoreVariantPlayerTag = -1;
    int32_t setScoreVariantEntityTag = -1;

    int32_t setScoreboardIdentityTypeOff             = -1;
    int32_t setScoreboardIdentityEntriesVecOff       = -1;
    int32_t setScoreboardIdentityEntryStride         = -1;
    int32_t setScoreboardIdentityPlayerIdOff         = -1;
    bool    setScoreboardIdentityHasOptionalPlayerId = false;
    int32_t setScoreboardIdentityPlayerIdHasValOff   = -1;

    [[nodiscard]] bool hasActorLinkLayout() const noexcept {
        return actorLinkAOff >= 0 && actorLinkBOff > actorLinkAOff && actorLinkStride >= 8
            && actorLinkStride - 8 >= actorLinkBOff;
    }
    [[nodiscard]] bool hasStartGameRemapLayout() const noexcept {
        return allResolved(startGameEntityIdOff, startGameRuntimeIdOff);
    }
    [[nodiscard]] bool hasAddPlayerRemapLayout() const noexcept {
        return hasAddPlayerPacketLayout() && hasActorLinkLayout()
            && allResolved(addPlayerLinksVecOff, addPlayerPlatformOnlineIdOff, addPlayerDeviceIdOff);
    }
    [[nodiscard]] bool hasAddActorRemapLayout() const noexcept {
        return hasAddActorPacketLayout() && hasActorLinkLayout() && addActorLinksVecOff >= 0;
    }
    [[nodiscard]] bool hasSetActorLinkPacketLayout() const noexcept {
        return hasActorLinkLayout() && setActorLinkOff >= 0;
    }
    [[nodiscard]] bool hasPlayerListRemapLayout() const noexcept {
        return hasPlayerListPacketLayout() && allResolved(playerListAddXuidOff, playerListAddPlatformOnlineIdOff);
    }
    [[nodiscard]] bool hasPlayerListSkinLayout() const noexcept {
        return hasPlayerListPacketLayout() && playerListEntryStride >= 8 && playerListAddSkinRefOff >= 0
            && playerListAddSkinRefOff <= playerListEntryStride - 8
            && allResolved(serializedSkinTrustedOff, serializedSkinPrimaryUserOff);
    }
    [[nodiscard]] bool hasUpdateTradeRemapLayout() const noexcept {
        return allResolved(updateTradeEntityIdOff, updateTradeLastPlayerOff);
    }
    [[nodiscard]] bool hasPlayerSkinPacketLayout() const noexcept {
        return allResolved(playerSkinUuidOff, playerSkinRefOff, serializedSkinTrustedOff, serializedSkinPrimaryUserOff);
    }
    [[nodiscard]] bool hasPlayerSkinPersonaLayout() const noexcept { return serializedSkinPersonaOff >= 0; }
    [[nodiscard]] bool hasSetScorePacketLayout() const noexcept {
        if (!allResolved(setScoreEntriesVecOff, setScorePlayerIdOff, setScoreEntityIdOff) || setScoreEntryStride < 8
            || std::max(setScorePlayerIdOff, setScoreEntityIdOff) > setScoreEntryStride - 8)
            return false;
        if (!setScoreIsVariantLayout) return allResolved(setScoreTypeOff, setScoreIdentityTypeOff);
        return allResolved(setScoreVariantTagOff, setScoreVariantPlayerTag, setScoreVariantEntityTag)
            && setScoreVariantPlayerTag != setScoreVariantEntityTag && setScoreVariantTagOff <= setScoreEntryStride - 4;
    }
    [[nodiscard]] bool hasSetScoreboardIdentityPacketLayout() const noexcept {
        return allResolved(
                   setScoreboardIdentityTypeOff,
                   setScoreboardIdentityEntriesVecOff,
                   setScoreboardIdentityPlayerIdOff
               )
            && setScoreboardIdentityEntryStride >= 8
            && setScoreboardIdentityPlayerIdOff <= setScoreboardIdentityEntryStride - 8
            && (!setScoreboardIdentityHasOptionalPlayerId
                || (setScoreboardIdentityPlayerIdHasValOff >= 0
                    && setScoreboardIdentityPlayerIdHasValOff < setScoreboardIdentityEntryStride));
    }
    [[nodiscard]] bool hasRemapCorePacketLayouts() const noexcept {
        return hasAddPlayerRemapLayout() && hasAddActorRemapLayout() && hasRemoveActorPacketLayout()
            && hasPlayerActionPacketLayout() && hasSetActorLinkPacketLayout() && hasPlayerListRemapLayout()
            && hasPlayerListSkinLayout() && hasPlayerSkinPacketLayout() && hasSetScorePacketLayout()
            && hasSetScoreboardIdentityPacketLayout();
    }
    [[nodiscard]] std::vector<std::string_view> missingRemapCoreGroups() const {
        std::vector<std::string_view> missing;
        if (!hasAddPlayerRemapLayout()) missing.emplace_back("AddPlayerPacket");
        if (!hasAddActorRemapLayout()) missing.emplace_back("AddActorPacket");
        if (!hasRemoveActorPacketLayout()) missing.emplace_back("RemoveActorPacket");
        if (!hasPlayerActionPacketLayout()) missing.emplace_back("PlayerActionPacket");
        if (!hasSetActorLinkPacketLayout()) missing.emplace_back("SetActorLinkPacket");
        if (!hasPlayerListRemapLayout()) missing.emplace_back("PlayerListPacket");
        if (!hasPlayerListSkinLayout()) missing.emplace_back("PlayerListSkin");
        if (!hasPlayerSkinPacketLayout()) missing.emplace_back("PlayerSkinPacket");
        if (!hasSetScorePacketLayout()) missing.emplace_back("SetScorePacket");
        if (!hasSetScoreboardIdentityPacketLayout()) missing.emplace_back("SetScoreboardIdentityPacket");
        return missing;
    }

    // Extended remap offsets are relative to the packet, including nested payload fields.
    int32_t takeItemActorItemIdOff            = -1;
    int32_t takeItemActorActorIdOff           = -1;
    int32_t actorEventRuntimeIdOff            = -1;
    int32_t mobEffectRuntimeIdOff             = -1;
    int32_t updateAttributesRuntimeIdOff      = -1;
    int32_t mobEquipmentRuntimeIdOff          = -1;
    // Optional MobEquipmentPacket fields (default -1; do not gate older layouts).
    int32_t mobEquipmentSelectedSlotOff       = -1;
    int32_t mobEquipmentContainerIdOff        = -1;
    int32_t mobArmorEquipmentRuntimeIdOff     = -1;
    int32_t setActorDataRuntimeIdOff          = -1;
    int32_t setActorMotionRuntimeIdOff        = -1;
    int32_t animateRuntimeIdOff               = -1;
    int32_t respawnRuntimeIdOff               = -1;
    int32_t bossEventBossIdOff                = -1;
    int32_t spawnParticleEffectActorIdOff     = -1;
    int32_t levelSoundEventActorIdOff         = -1;
    int32_t emoteRuntimeIdOff                 = -1;
    int32_t emoteXuidOff                      = -1;
    int32_t emotePlatformIdOff                = -1;
    int32_t updatePlayerGameTypeTargetOff     = -1;
    int32_t emoteListRuntimeIdOff             = -1;
    int32_t motionPredictionHintsRuntimeIdOff = -1;
    int32_t animateEntityRuntimeIdsVecOff     = -1;
    int32_t updateAbilitiesTargetPlayerOff    = -1;
    int32_t movementEffectRuntimeIdOff        = -1;
    int32_t playerUpdateEntityOverridesIdOff  = -1;
    int32_t playerLocationIdOff               = -1;

    [[nodiscard]] bool hasTakeItemActorPacketLayout() const noexcept {
        return allResolved(takeItemActorItemIdOff, takeItemActorActorIdOff)
            && takeItemActorItemIdOff != takeItemActorActorIdOff;
    }
    [[nodiscard]] bool hasEmotePacketLayout() const noexcept {
        return allResolved(emoteRuntimeIdOff, emoteXuidOff, emotePlatformIdOff) && emoteRuntimeIdOff < emoteXuidOff
            && emoteXuidOff < emotePlatformIdOff;
    }
    [[nodiscard]] bool hasAnimateEntityPacketLayout() const noexcept { return animateEntityRuntimeIdsVecOff >= 0; }
    [[nodiscard]] bool hasRemapExtPacketLayouts() const noexcept { return checkRemapExtGroups(nullptr); }
    [[nodiscard]] bool hasRemapAllPacketLayouts() const noexcept {
        return hasRemapCorePacketLayouts() && hasRemapExtPacketLayouts();
    }
    [[nodiscard]] std::vector<std::string_view> missingRemapAllGroups() const {
        auto missing = missingRemapCoreGroups();
        checkRemapExtGroups(&missing);
        return missing;
    }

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
        bool const clientRequest = levelChunkClientNeedsSubchunksOff >= 0 || levelChunkClientReqLimitHasValOff >= 0;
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

    [[nodiscard]] inline bool hasLevelSettingsLaunchLayout() const noexcept {
        return allResolved(
            levelSettingsSeedOff,
            levelSettingsGameTypeOff,
            levelSettingsForceGameTypeOff,
            levelSettingsGeneratorOff,
            levelSettingsImmutableWorldOff,
            levelSettingsMultiplayerIntentOff,
            levelSettingsLanBroadcastIntentOff,
            levelSettingsDaylightCycleOff,
            levelSettingsDisablePlayerInteractionsOff,
            levelSettingsDefaultSpawnOff,
            levelSettingsDayCycleStopTimeOff,
            levelSettingsGameRulesOff,
            gameRulesVecOff,
            gameRuleStride,
            gameRuleEnabledOff,
            gameRuleTypeOff,
            gameRuleValueOff,
            gameRuleNameOff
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

    [[nodiscard]] bool hasStartGameWorldIdentity() const noexcept {
        return startGameLevelIdOff >= 0 && startGameLevelNameOff >= 0;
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

    [[nodiscard]] inline bool hasGameRuleInlineInit() const noexcept {
        return allResolved(gameRuleInlineFlagsOff, gameRuleInlineSentinelOff, gameRuleInlineConfigOff)
            && gameRuleInlineFlagsOff > gameRuleNameOff
            && gameRuleInlineFlagsOff + int64_t(sizeof(uint32_t)) == gameRuleEditableOff
            && gameRuleInlineSentinelOff > gameRuleEditableOff
            && gameRuleInlineSentinelOff + 2 * int64_t(sizeof(uintptr_t)) <= gameRuleInlineConfigOff
            && gameRuleInlineConfigOff + int64_t(sizeof(gameRuleInlineConfigVal)) <= gameRuleStride;
    }

    [[nodiscard]] inline bool hasGameRulesChangedPacketLayout() const noexcept {
        return allResolved(
                   gameRulesChangedVecOff,
                   gameRuleStride,
                   gameRuleEnabledOff,
                   gameRuleTypeOff,
                   gameRuleValueOff,
                   gameRuleNameOff,
                   gameRuleEditableOff,
                   gameRuleVariantTagOff
               )
            && (!gameRuleNeedsDefaultCtor || gameRuleDefaultCtorVa != 0 || hasGameRuleInlineInit());
    }

    [[nodiscard]] inline bool hasSetTimePacketLayout() const noexcept { return allResolved(setTimeTimeOff); }

    [[nodiscard]] inline bool hasLevelEventPacketLayout() const noexcept {
        return allResolved(levelEventIdOff, levelEventPosOff, levelEventDataOff);
    }

    [[nodiscard]] inline bool hasAddActorPacketLayout() const noexcept {
        return allResolved(
            addActorEntityIdOff,
            addActorRuntimeIdOff,
            addActorTypeStrOff,
            addActorPosOff,
            addActorRotOff,
            addActorHeadYawOff,
            addActorBodyYawOff
        );
    }

    [[nodiscard]] inline bool hasRemoveActorPacketLayout() const noexcept {
        return allResolved(removeActorEntityIdOff);
    }

    [[nodiscard]] inline bool hasChangeDimensionPacketLayout() const noexcept {
        return allResolved(changeDimensionDimOff, changeDimensionPosOff);
    }

    [[nodiscard]] inline bool hasPlayerActionPacketLayout() const noexcept {
        return allResolved(playerActionActionOff, playerActionRuntimeIdOff);
    }

    [[nodiscard]] inline bool hasSetDisplayObjectivePacketLayout() const noexcept {
        return allResolved(setDisplayObjSlotOff, setDisplayObjNameOff);
    }

    [[nodiscard]] inline bool hasRemoveObjectivePacketLayout() const noexcept { return allResolved(removeObjNameOff); }

    [[nodiscard]] inline bool hasContainerOpenPacketLayout() const noexcept {
        return allResolved(containerOpenIdOff, containerOpenTypeOff, containerOpenPosOff, containerOpenEntityIdOff);
    }

    [[nodiscard]] inline bool hasContainerClosePacketLayout() const noexcept {
        return allResolved(containerCloseIdOff, containerCloseTypeOff, containerCloseServerInitiatedOff);
    }

    [[nodiscard]] inline bool hasUpdateTradePacketLayout() const noexcept {
        return allResolved(
            updateTradeContainerIdOff,
            updateTradeContainerTypeOff,
            updateTradeSizeOff,
            updateTradeTraderTierOff,
            updateTradeEntityIdOff,
            updateTradeLastPlayerOff
        );
    }

    [[nodiscard]] inline bool hasUpdateEquipPacketLayout() const noexcept {
        return allResolved(
            updateEquipContainerIdOff,
            updateEquipContainerTypeOff,
            updateEquipSizeOff,
            updateEquipEntityIdOff
        );
    }

    [[nodiscard]] inline bool hasPhase1PacketLayouts() const noexcept {
        return hasSubChunkPacketLayout() && hasSubChunkRequestPacketLayout() && hasLevelChunkPacketLayout()
            && hasMovePlayerPacketLayout() && hasMoveActorAbsolutePacketLayout() && hasStartGamePacketLayout()
            && hasAddPlayerPacketLayout() && hasPlayerListPacketLayout();
    }

    [[nodiscard]] inline bool hasPhase2PacketLayouts() const noexcept {
        return hasGameRulesChangedPacketLayout() && hasSetTimePacketLayout() && hasLevelEventPacketLayout()
            && hasAddActorPacketLayout() && hasRemoveActorPacketLayout() && hasChangeDimensionPacketLayout()
            && hasPlayerActionPacketLayout() && hasSetDisplayObjectivePacketLayout() && hasRemoveObjectivePacketLayout()
            && hasContainerOpenPacketLayout() && hasContainerClosePacketLayout() && hasUpdateTradePacketLayout()
            && hasUpdateEquipPacketLayout();
    }

    [[nodiscard]] inline bool hasAllPacketLayouts() const noexcept {
        return hasPhase1PacketLayouts() && hasPhase2PacketLayouts();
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

    // Packet group names whose layout predicates failed, in Phase 2 order.
    [[nodiscard]] std::vector<std::string_view> missingPhase2Groups() const {
        std::vector<std::string_view> missing;
        missing.reserve(12);
        if (!hasGameRulesChangedPacketLayout()) missing.emplace_back("GameRulesChangedPacket");
        if (!hasSetTimePacketLayout()) missing.emplace_back("SetTimePacket");
        if (!hasLevelEventPacketLayout()) missing.emplace_back("LevelEventPacket");
        if (!hasAddActorPacketLayout()) missing.emplace_back("AddActorPacket");
        if (!hasRemoveActorPacketLayout()) missing.emplace_back("RemoveActorPacket");
        if (!hasChangeDimensionPacketLayout()) missing.emplace_back("ChangeDimensionPacket");
        if (!hasPlayerActionPacketLayout()) missing.emplace_back("PlayerActionPacket");
        if (!hasSetDisplayObjectivePacketLayout()) missing.emplace_back("SetDisplayObjectivePacket");
        if (!hasRemoveObjectivePacketLayout()) missing.emplace_back("RemoveObjectivePacket");
        if (!hasContainerOpenPacketLayout()) missing.emplace_back("ContainerOpenPacket");
        if (!hasContainerClosePacketLayout()) missing.emplace_back("ContainerClosePacket");
        if (!hasUpdateTradePacketLayout()) missing.emplace_back("UpdateTradePacket");
        if (!hasUpdateEquipPacketLayout()) missing.emplace_back("UpdateEquipPacket");
        return missing;
    }

private:
    bool checkRemapExtGroups(std::vector<std::string_view>* missing) const {
        bool complete = true;
        auto check    = [&](std::string_view name, bool ready) {
            if (ready) return;
            complete = false;
            if (missing) missing->push_back(name);
        };
        check("TakeItemActorPacket", hasTakeItemActorPacketLayout());
        check("ActorEventPacket", actorEventRuntimeIdOff >= 0);
        check("MobEffectPacket", mobEffectRuntimeIdOff >= 0);
        check("UpdateAttributesPacket", updateAttributesRuntimeIdOff >= 0);
        check("MobEquipmentPacket", mobEquipmentRuntimeIdOff >= 0);
        check("MobArmorEquipmentPacket", mobArmorEquipmentRuntimeIdOff >= 0);
        check("SetActorDataPacket", setActorDataRuntimeIdOff >= 0);
        check("SetActorMotionPacket", setActorMotionRuntimeIdOff >= 0);
        check("AnimatePacket", animateRuntimeIdOff >= 0);
        check("RespawnPacket", respawnRuntimeIdOff >= 0);
        check("BossEventPacket", bossEventBossIdOff >= 0);
        check("SpawnParticleEffectPacket", spawnParticleEffectActorIdOff >= 0);
        check("LevelSoundEventPacket", levelSoundEventActorIdOff >= 0);
        check("EmotePacket", hasEmotePacketLayout());
        check("UpdatePlayerGameTypePacket", updatePlayerGameTypeTargetOff >= 0);
        check("EmoteListPacket", emoteListRuntimeIdOff >= 0);
        check("MotionPredictionHintsPacket", motionPredictionHintsRuntimeIdOff >= 0);
        check("AnimateEntityPacket", hasAnimateEntityPacketLayout());
        check("UpdateAbilitiesPacket", updateAbilitiesTargetPlayerOff >= 0);
        check("MovementEffectPacket", movementEffectRuntimeIdOff >= 0);
        check("PlayerUpdateEntityOverridesPacket", playerUpdateEntityOverridesIdOff >= 0);
        check("PlayerLocationPacket", playerLocationIdOff >= 0);
        return complete;
    }

    [[nodiscard]] static constexpr bool resolved(int32_t offset) noexcept { return offset >= 0; }

    template <typename... Offsets>
    [[nodiscard]] static constexpr bool allResolved(Offsets... offsets) noexcept {
        return (resolved(offsets) && ...);
    }
};

} // namespace playback::platform::android
