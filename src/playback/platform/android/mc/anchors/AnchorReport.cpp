#include "playback/platform/android/mc/anchors/AnchorReport.h"

#include "playback/platform/android/runtime/AndroidGameAnchors.h"
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
#include "playback/utils/Log.h"
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <sstream>
#include <string_view>

namespace playback::platform::android {

namespace anchors_detail {

[[nodiscard]] std::string detectMajorLine(AndroidGameAnchors const& a) {
    // Structural classification using decoded offsets and RTTI vtable slot counts
    if (a.mcSimTimerOff >= 0xE0 || a.actorStateVectorOff >= 0x228 || a.necSlotCount >= 260 || a.lpSlotCount >= 247) {
        return "26.6x";
    }
    if (a.mcSimTimerOff == 0xD8 || (a.levelSlotCount == 413 && a.necSlotCount == 256)) {
        return "26.5x";
    }
    if (a.mcSimTimerOff == 0xD0 || a.ciOptionsOff == 0xC80 || a.levelSlotCount == 412) {
        return "26.4x";
    }
    if (a.ciOptionsOff == 0xB98 || (a.levelSlotCount == 410 && a.necSlotCount == 254)) {
        return "26.3x";
    }
    if (a.ciOptionsOff == 0xB68 || (a.levelSlotCount == 409 && a.necSlotCount == 251)) {
        return "26.2x";
    }
    if (a.ciOptionsOff == 0xB38 || (a.levelSlotCount == 408 && a.necSlotCount == 249)) {
        return "26.1x";
    }

    // Build-ID fallback for stripped/unexpected layouts
    struct BuildIdLine {
        char const* buildId;
        char const* line;
    };
    static constexpr std::array<BuildIdLine, 13> kKnownBuildIds = {
        {
         {"cccca5f512a0a69180ed81dff2670da26a82270a", "26.1x"},
         {"f07e2092cb79a8d008764bd7ecc1a70dbd3c53a1", "26.1x"},
         {"f34ca70640599fb4e638e664911eb40e97511978", "26.2x"},
         {"f63cd9d5270c274bb9422f050a3677ccdeb8b8b5", "26.2x"},
         {"2dd6f453b4cfadea91a35e498a1055601a22850a", "26.3x"},
         {"2e318db12824cadb2618754ab7c82fa96fb30659", "26.3x"},
         {"5893edc8d56c93cbdb50e0f9436320236b78c89d", "26.4x"},
         {"868e275cb295e9a275bb29d2258edc2f7dc48761", "26.4x"},
         {"afa62bd3385161f1facfe36aad58ac63998f46d2", "26.5x"},
         {"56de9eed077631e03a31f4f58eb2f0e00071d335", "26.5x"},
         {"eb291b883dfdfaff70c4999c2eabd61885ae3e15", "26.6x"},
         {"c60fa32908019eecae39ebfe7bac5755dc35cde2", "26.6x"},
         {"e96ddd68541814923c35460f8b99f27a66c51232", "26.6x"},
         }
    };
    for (auto const& entry : kKnownBuildIds) {
        if (a.buildIdHex == entry.buildId) {
            return entry.line;
        }
    }
    return "unknown";
}

namespace {

[[nodiscard]] std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8u);
    for (char ch : s) {
        switch (ch) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (auto const byte = static_cast<unsigned char>(ch); byte < 0x20u) {
                constexpr char hex[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(hex[byte >> 4]);
                out.push_back(hex[byte & 0x0fu]);
            } else {
                out.push_back(ch);
            }
            break;
        }
    }
    return out;
}

[[nodiscard]] std::string formatRvaHex(uintptr_t va, uintptr_t bias) {
    if (va == 0 || va < bias) return "null";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "\"0x%llx\"", static_cast<unsigned long long>(va - bias));
    return std::string(buf);
}

[[nodiscard]] std::string formatSignedHex(int64_t val) {
    if (val < 0) return "null";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "\"0x%llx\"", static_cast<unsigned long long>(val));
    return std::string(buf);
}

} // namespace

} // namespace anchors_detail

namespace {

// One row per counted anchor. Unresolved means the field still holds its default:
// Slots, offsets and strides default to -1; addresses, counts and type hashes default to 0.
#define PLAYBACK_ANCHOR_PTR_FIELDS(X)                                                                                  \
    X(vtableClientInstance)                                                                                            \
    X(vtableMinecraftGame)                                                                                             \
    X(vtableMinecraft)                                                                                                 \
    X(vtableLevel)                                                                                                     \
    X(vtableServerLevel)                                                                                               \
    X(vtableMultiPlayerLevel)                                                                                          \
    X(vtableDimension)                                                                                                 \
    X(vtableTheEndDimension)                                                                                           \
    X(vtableLocalPlayer)                                                                                               \
    X(vtablePlayer)                                                                                                    \
    X(vtableServerPlayer)                                                                                              \
    X(vtableActor)                                                                                                     \
    X(vtableSceneStack)                                                                                                \
    X(vtableBlockSource)                                                                                               \
    X(vtableStringByteInput)                                                                                           \
    X(vtableCompoundTag)                                                                                               \
    X(vtableInventory)                                                                                                 \
    X(vtableItemStack)                                                                                                 \
    X(vtableItemStackBase)                                                                                             \
    X(vtableOptions)                                                                                                   \
    X(vtableLevelRenderer)                                                                                             \
    X(vtableLevelRendererPlayer)                                                                                       \
    X(vtableLevelRendererCamera)                                                                                       \
    X(vtableLoopbackPacketSender)                                                                                      \
    X(vtableReadOnlyBinaryStream)                                                                                      \
    X(vtableBinaryStream)                                                                                              \
    X(vtableNetEventCallback)                                                                                          \
    X(vtableClientNetworkHandler)                                                                                      \
    X(vtableSoundSystemFMOD)                                                                                           \
    X(vtableBgfxRendererContextGL)                                                                                     \
    X(vtablePacket)                                                                                                    \
    X(vtableGuiData)                                                                                                   \
    X(ciSlotCount)                                                                                                     \
    X(mgSlotCount)                                                                                                     \
    X(mcSlotCount)                                                                                                     \
    X(levelSlotCount)                                                                                                  \
    X(serverLevelSlotCount)                                                                                            \
    X(clientLevelSlotCount)                                                                                            \
    X(dimensionSlotCount)                                                                                              \
    X(theEndDimensionSlotCount)                                                                                        \
    X(lpSlotCount)                                                                                                     \
    X(playerSlotCount)                                                                                                 \
    X(serverPlayerSlotCount)                                                                                           \
    X(actorSlotCount)                                                                                                  \
    X(sceneStackSlotCount)                                                                                             \
    X(blockSourceSlotCount)                                                                                            \
    X(optionsSlotCount)                                                                                                \
    X(lrSlotCount)                                                                                                     \
    X(lrpSlotCount)                                                                                                    \
    X(lrcSlotCount)                                                                                                    \
    X(lpsSlotCount)                                                                                                    \
    X(necSlotCount)                                                                                                    \
    X(cnhSlotCount)                                                                                                    \
    X(ssfSlotCount)                                                                                                    \
    X(bgfxGlSlotCount)                                                                                                 \
    X(mscSlotCount)                                                                                                    \
    X(smscSlotCount)                                                                                                   \
    X(msmSlotCount)                                                                                                    \
    X(llcSlotCount)                                                                                                    \
    X(ciUpdateVa)                                                                                                      \
    X(scopedItemRegistryCtorVa)                                                                                        \
    X(scopedItemRegistryDtorVa)                                                                                        \
    X(itemRegistryGetVa)                                                                                               \
    X(weakPtrReleaseWeakVa)                                                                                            \
    X(ciGetLocalPlayerVa)                                                                                              \
    X(ciGetMinecraftGameVa)                                                                                            \
    X(ciGetLevelVa)                                                                                                    \
    X(ciGetLevelConstVa)                                                                                               \
    X(mcGetLevelVa)                                                                                                    \
    X(ciIsLeaveGameDoneVa)                                                                                             \
    X(ciGetOptionsVa)                                                                                                  \
    X(ciGetOptionsConstVa)                                                                                             \
    X(ciGetLevelRendererVa)                                                                                            \
    X(ciSetCameraEntityVa)                                                                                             \
    X(ciGetCameraEntityVa)                                                                                             \
    X(ciSetCameraTargetEntityVa)                                                                                       \
    X(ciGetCameraTargetEntityVa)                                                                                       \
    X(ciIsInGameVa)                                                                                                    \
    X(ciIsShowingMenuVa)                                                                                               \
    X(ciIsProgressScreenVa)                                                                                            \
    X(ciIsWorldLoadingProgressScreenVa)                                                                                \
    X(ciRequestLeaveGameVa)                                                                                            \
    X(ciRequestLeaveGameAsyncVa)                                                                                       \
    X(ciGetGuiDataVa)                                                                                                  \
    X(ciOnGameEventNotificationVa)                                                                                     \
    X(clientInstanceOnTickVa)                                                                                          \
    X(mcUpdateVa)                                                                                                      \
    X(mcUpdateGraphicsVa)                                                                                              \
    X(mcOuterUpdateVa)                                                                                                 \
    X(mcSetSimTimePauseVa)                                                                                             \
    X(mcSetSimTimeScaleVa)                                                                                             \
    X(mcGetSimPausedVa)                                                                                                \
    X(timerGetTimeScaleVa)                                                                                             \
    X(timerSetTimeScaleVa)                                                                                             \
    X(timerAdvanceTimeVa)                                                                                              \
    X(subChunkStateGetVa)                                                                                              \
    X(subChunkStateSetVa)                                                                                              \
    X(levelTickVa)                                                                                                     \
    X(levelSetTimeVa)                                                                                                  \
    X(levelSetSimPausedVa)                                                                                             \
    X(clientLevelGetDimensionVa)                                                                                       \
    X(serverLevelGetOrCreateDimensionVa)                                                                               \
    X(serverLevelGetPlayerByUuidVa)                                                                                    \
    X(serverPlayerChangeDimensionVa)                                                                                   \
    X(levelRequestPlayerChangeDimensionVa)                                                                             \
    X(serverLevelSubTickVa)                                                                                            \
    X(clientLevelTickVa)                                                                                               \
    X(sceneStackGetTopScreenNameVa)                                                                                    \
    X(ciGetCurrentSceneStackVa)                                                                                        \
    X(sceneStackSchedulePopVa)                                                                                         \
    X(sceneStackGetScheduledPopCountVa)                                                                                \
    X(sceneStackIsOnSceneStackVa)                                                                                      \
    X(levelFetchEntityVa)                                                                                              \
    X(levelGetRuntimeEntityVa)                                                                                         \
    X(levelGetRuntimeEntityImplVa)                                                                                     \
    X(levelGetRuntimeActorListVa)                                                                                      \
    X(levelForEachPlayerVa)                                                                                            \
    X(levelForEachPlayerConstVa)                                                                                       \
    X(levelGetActiveUsersVa)                                                                                           \
    X(actorIsAliveVa)                                                                                                  \
    X(actorTryCreateAddActorPacketVa)                                                                                  \
    X(movementInterpolatorStopVa)                                                                                      \
    X(blockSourceSetBlockVa)                                                                                           \
    X(blockSourceSetExtraBlockVa)                                                                                      \
    X(compoundTagDeletingDtorVa)                                                                                       \
    X(nbtIoReadVa)                                                                                                     \
    X(tryGetBlockFromNbtVa)                                                                                            \
    X(itemStackDtorVa)                                                                                                 \
    X(itemStackBaseLoadVa)                                                                                             \
    X(itemStackFromTagVa)                                                                                              \
    X(actorSetArmorVa)                                                                                                 \
    X(actorSetCarriedItemVa)                                                                                           \
    X(actorSetOffhandSlotVa)                                                                                           \
    X(actorGetDimensionBlockSourceVa)                                                                                  \
    X(dimGetBlockSourceVa)                                                                                             \
    X(blockSourceGetBlockEntityVa)                                                                                     \
    X(blockSourceClipVa)                                                                                               \
    X(blockSourceGetDimensionIdVa)                                                                                     \
    X(blockSourceGetLevelVa)                                                                                           \
    X(blockSourceGetBlockVa)                                                                                           \
    X(blockSourceGetExtraBlockVa)                                                                                      \
    X(levelGetLevelIdVa)                                                                                               \
    X(blockSourceGetBiomeVa)                                                                                           \
    X(biomeGetTemperatureVa)                                                                                           \
    X(biomeRegistryLookupByIdVa)                                                                                       \
    X(hitResultWeakRefReleaseVa)                                                                                       \
    X(actorGetPositionVa)                                                                                              \
    X(actorGetYawLeafVa)                                                                                               \
    X(actorGetInterpolatedRotationVa)                                                                                  \
    X(actorTeleportToVa)                                                                                               \
    X(playerTeleportToVa)                                                                                              \
    X(localPlayerTeleportToVa)                                                                                         \
    X(lpLocalPlayerTurnVa)                                                                                             \
    X(lpApplyTurnDeltaVa)                                                                                              \
    X(dimensionGetIdVa)                                                                                                \
    X(dimensionTypeGetterVa)                                                                                           \
    X(actorLerpMotionVa)                                                                                               \
    X(actorSetPosVa)                                                                                                   \
    X(actorSetPosImplVa)                                                                                               \
    X(actorSetRotVa)                                                                                                   \
    X(actorGetPosPrevVa)                                                                                               \
    X(actorGetPosDeltaVa)                                                                                              \
    X(lrGetLevelRendererPlayerVa)                                                                                      \
    X(lrcCameraPosUpdaterVa)                                                                                           \
    X(lrpPreRenderUpdateVa)                                                                                            \
    X(lrcRenderVa)                                                                                                     \
    X(lrpGetFovVa)                                                                                                     \
    X(lrpSetupCameraVa)                                                                                                \
    X(lrRenderLevelVa)                                                                                                 \
    X(particleEngineTickVa)                                                                                            \
    X(particleEngineRenderVa)                                                                                          \
    X(particleSystemEngineRenderVa)                                                                                    \
    X(particleEngineRenderCustomParticlesVa)                                                                           \
    X(itemInHandRendererTickVa)                                                                                        \
    X(optionsSetPlayerViewPerspectiveVa)                                                                               \
    X(optionsGetPlayerViewPerspectiveVa)                                                                               \
    X(optionsGetHideHudVa)                                                                                             \
    X(hudTouchControlsVisibleVa)                                                                                       \
    X(optionsSetHideHudVa)                                                                                             \
    X(vtableMinecraftScreenController)                                                                                 \
    X(vtableStartMenuScreenController)                                                                                 \
    X(vtableMinecraftScreenModel)                                                                                      \
    X(mscTickVa)                                                                                                       \
    X(smscTickVa)                                                                                                      \
    X(msmStartLocalServerAsyncVa)                                                                                      \
    X(levelSettingsDefaultCtorVa)                                                                                      \
    X(levelSettingsFromLevelDataCtorVa)                                                                                \
    X(levelSettingsDtorVa)                                                                                             \
    X(vtableMinecraftGameServerStartup)                                                                                \
    X(igssCanStartLocalServerVa)                                                                                       \
    X(igssStartLocalServerAsyncVa)                                                                                     \
    X(igssIsInServerVa)                                                                                                \
    X(mgGetLevelListCacheVa)                                                                                           \
    X(mgGetServerInstanceVa)                                                                                           \
    X(mgIsInServerVa)                                                                                                  \
    X(vtableLevelListCache)                                                                                            \
    X(loopbackSendVa)                                                                                                  \
    X(loopbackSendToServerVa)                                                                                          \
    X(loopbackSendToClientVa)                                                                                          \
    X(mcPacketsCreatePacketVa)                                                                                         \
    X(cnhHandleMovePlayerVa)                                                                                           \
    X(cnhHandleLevelChunkVa)                                                                                           \
    X(cnhHandleSetTimeVa)                                                                                              \
    X(cnhHandleStartGameVa)                                                                                            \
    X(cnhHandleAddActorVa)                                                                                             \
    X(cnhHandleAddPlayerVa)                                                                                            \
    X(vtableScreenController)                                                                                          \
    X(scSlotCount)                                                                                                     \
    X(vtablePauseScreenController)                                                                                     \
    X(pscSlotCount)                                                                                                    \
    X(vtableHudScreenController)                                                                                       \
    X(hscSlotCount)                                                                                                    \
    X(scHandleEventVa)                                                                                                 \
    X(scBind4Va)                                                                                                       \
    X(hscTickVa)                                                                                                       \
    X(hscShowSurvivalUiVa)                                                                                             \
    X(actorIsSpectatorVa)                                                                                              \
    X(uiPropertyBagSetBoolVa)                                                                                          \
    X(uiPropertyBagSetStringVa)                                                                                        \
    X(msmLeaveScreenVa)                                                                                                \
    X(theEndDimensionTickVa)                                                                                           \
    X(worldClockSetStoppedVa)                                                                                          \
    X(dimensionGetTimeOfDayVa)                                                                                         \
    X(lrpTickRainVa)                                                                                                   \
    X(vtableRemotePlayer)                                                                                              \
    X(vtableActorRenderDispatcher)                                                                                     \
    X(ardExtractRenderTextObjectsVa)                                                                                   \
    X(vtableContainerScreenController)                                                                                 \
    X(vtableUIScene)                                                                                                   \
    X(steadyClockNowPltVa)                                                                                             \
    X(screenViewRenderVa)                                                                                              \
    X(gameRendererRenderCurrentFrameVa)                                                                                \
    X(gameRendererSetLowFreqUIRenderVa)                                                                                \
    X(ciSetThrottlingVa)                                                                                               \
    X(sceneClearPassCreateVa)                                                                                          \
    X(sceneClearPassExecuteVa)                                                                                         \
    X(bgfxSetViewClearVa)                                                                                              \
    X(lrcRenderSkyVa)                                                                                                  \
    X(lrcRenderCloudsVa)                                                                                               \
    X(vtableParticleEngine)                                                                                            \
    X(particleEngineClearVa)                                                                                           \
    X(vtableParticleSystemEngine)                                                                                      \
    X(particleSystemEngineClearVa)                                                                                     \
    X(renderChunkClearMeshDataVa)                                                                                      \
    X(renderChunkGeometryResetVa)                                                                                      \
    X(renderChunkEndRebuildVa)                                                                                         \
    X(ssfUpdateThunkVa)                                                                                                \
    X(ssfUpdateVa)                                                                                                     \
    X(ssfStreamPauseVa)                                                                                                \
    X(ssfSetOutputDeviceVa)                                                                                            \
    X(ssfEnableVa)                                                                                                     \
    X(ssfLoadFromMemoryVa)                                                                                             \
    X(actorRenderDispatcherRender6Va)                                                                                  \
    X(actorRenderDispatcherRender5Va)                                                                                  \
    X(actorRenderDispatcherRender3Va)                                                                                  \
    X(actorRenderDispatcherGetRendererVa)                                                                              \
    X(actorSetActorRendererIdVa)                                                                                       \
    X(hashedStringMoveAssignVa)                                                                                        \
    X(hashedStringCopyAssignVa)                                                                                        \
    X(fullScreenEffectRendererRenderVa)                                                                                \
    X(playerIsScopingVa)                                                                                               \
    X(actorGetEffectVa)                                                                                                \
    X(actorHasEffectVa)                                                                                                \
    X(hudVignetteRendererRenderVa)                                                                                     \
    X(mapItemGetMapIdVa)                                                                                               \
    X(mapItemSavedDataGetFullDataPacketVa)                                                                             \
    X(onScreenEffectRenderVa)                                                                                          \
    X(itemInHandRendererOverlayRenderVa)                                                                               \
    X(vanillaOffsetGetCameraPosVa)                                                                                     \
    X(actorIsOnFireVa)                                                                                                 \
    X(vanillaCameraApiTryGetPortalDataVa)                                                                              \
    X(togglePerspectiveVa)                                                                                             \
    X(entityGetStatusFlagVa)                                                                                           \
    X(entitySetStatusFlagVa)                                                                                           \
    X(onGroundSetFlagVa)                                                                                               \
    X(fallFlyTicksAssureVa)                                                                                            \
    X(fallFlyTicksEmplaceRawVa)                                                                                        \
    X(itemInUseTicksDuringMovementAssureVa)                                                                            \
    X(itemInUseAssureVa)                                                                                               \
    X(itemInUseEmplaceRawVa)                                                                                           \
    X(levelRendererPlayerBobViewVa)                                                                                    \
    X(levelRendererPlayerGetFovWithoutGameplayVa)                                                                      \
    X(actorGetSpatialNetworkDataVa)                                                                                    \
    X(subChunkResetLightsVa)                                                                                           \
    X(subChunkResetVa)                                                                                                 \
    X(subChunkSetBlocksToUniformVa)                                                                                    \
    X(levelChunkDeserializeSubChunkVa)                                                                                 \
    X(levelChunkDeserializeBiomesVa)                                                                                   \
    X(levelChunkDeserializeBorderBlocksVa)                                                                             \
    X(levelChunkGetSubChunkVa)                                                                                         \
    X(mgGetResourcePackRepoVa)                                                                                         \
    X(ciGetResourcePackRepoVa)                                                                                         \
    X(vtableResourcePackRepository)                                                                                    \
    X(vtableBlockMatInstDesc)                                                                                          \
    X(vtableAppPlatform)                                                                                               \
    X(vtableAppPlatformAndroid)                                                                                        \
    X(rprRefreshPacksVa)                                                                                               \
    X(rprIsResourcePackLoadedVa)                                                                                       \
    X(rprAddWorldPackSourceVa)                                                                                         \
    X(rprAddWorldResourcePacksVa)                                                                                      \
    X(rprRemovePacksLoadedFromWorldVa)                                                                                 \
    X(mgSetRenderingSizeVa)                                                                                            \
    X(mgSetUiSizeVa)                                                                                                   \
    X(ciGetViewportInfoVa)                                                                                             \
    X(ciSetViewportInfoVa)                                                                                             \
    X(bgfxGlUpdateResolutionVa)                                                                                        \
    X(bgfxGlContextResizeVa)                                                                                           \
    X(bgfxGlSubmitVa)                                                                                                  \
    X(itemInUseTypeHash)

#define PLAYBACK_ANIMATION_OFFSETS(X)                                                                                  \
    X(playerPortalEffectTimeOff)                                                                                       \
    X(playerOPortalEffectTimeOff)                                                                                      \
    X(mobSwingingOff)                                                                                                  \
    X(mobSwingingHandOff)                                                                                              \
    X(mobSwingTimeOff)                                                                                                 \
    X(mobAttackAnimOff)                                                                                                \
    X(mobOAttackAnimOff)                                                                                               \
    X(mobOTiltOff)                                                                                                     \
    X(mobTiltOff)                                                                                                      \
    X(itemInHandStateOwnerOff)                                                                                         \
    X(itemInHandStateVtableOff)                                                                                        \
    X(itemInHandLastTimeOff)                                                                                           \
    X(itemInHandElapsedOff)                                                                                            \
    X(itemInHandHeightOff)                                                                                             \
    X(itemInHandOldHeightOff)                                                                                          \
    X(itemInHandOffHandHeightOff)                                                                                      \
    X(itemInHandOldOffHandHeightOff)

#define PLAYBACK_ANCHOR_INT_FIELDS(X)                                                                                  \
    PLAYBACK_ANIMATION_OFFSETS(X)                                                                                      \
    X(ciUpdateSlot)                                                                                                    \
    X(ciGetLocalPlayerSlot)                                                                                            \
    X(ciGetMinecraftGameSlot)                                                                                          \
    X(ciMinecraftGameOff)                                                                                              \
    X(ciGetLevelSlot)                                                                                                  \
    X(ciGetLevelConstSlot)                                                                                             \
    X(mcLevelOff)                                                                                                      \
    X(ciIsLeaveGameDoneSlot)                                                                                           \
    X(levelIsLeaveGameDoneSlot)                                                                                        \
    X(ciMinecraftOff)                                                                                                  \
    X(ciGetOptionsSlot)                                                                                                \
    X(ciGetOptionsConstSlot)                                                                                           \
    X(ciOptionsOff)                                                                                                    \
    X(ciGetLevelRendererSlot)                                                                                          \
    X(ciLevelRendererOff)                                                                                              \
    X(ciSetCameraEntitySlot)                                                                                           \
    X(ciGetCameraEntitySlot)                                                                                           \
    X(ciCameraEntityOff)                                                                                               \
    X(ciSetCameraTargetEntitySlot)                                                                                     \
    X(ciGetCameraTargetEntitySlot)                                                                                     \
    X(ciCameraTargetEntityOff)                                                                                         \
    X(ciIsInGameSlot)                                                                                                  \
    X(ciIsShowingMenuSlot)                                                                                             \
    X(ciIsProgressScreenSlot)                                                                                          \
    X(ciIsWorldLoadingProgressScreenSlot)                                                                              \
    X(ciRequestLeaveGameSlot)                                                                                          \
    X(ciRequestLeaveGameAsyncSlot)                                                                                     \
    X(ciGetGuiDataSlot)                                                                                                \
    X(ciGuiDataOff)                                                                                                    \
    X(guiDataScaleOff)                                                                                                 \
    X(ciOnGameEventNotificationSlot)                                                                                   \
    X(mcSetSimTimePauseSlot)                                                                                           \
    X(mcSetSimTimeScaleSlot)                                                                                           \
    X(mcGetSimPausedSlot)                                                                                              \
    X(mcSimTimerOff)                                                                                                   \
    X(timerTimeScaleOff)                                                                                               \
    X(timerTicksPerSecondOff)                                                                                          \
    X(timerTicksOff)                                                                                                   \
    X(timerAlphaOff)                                                                                                   \
    X(timerPassedTimeOff)                                                                                              \
    X(levelTickSlot)                                                                                                   \
    X(levelSetTimeSlot)                                                                                                \
    X(levelSetSimPausedSlot)                                                                                           \
    X(levelTimeManagerOff)                                                                                             \
    X(clientLevelGetDimensionSlot)                                                                                     \
    X(serverLevelGetOrCreateDimensionSlot)                                                                             \
    X(serverLevelGetPlayerByUuidSlot)                                                                                  \
    X(serverPlayerChangeDimensionSlot)                                                                                 \
    X(levelRequestPlayerChangeDimensionSlot)                                                                           \
    X(dimensionWaitComponentStride)                                                                                    \
    X(userEntityIdComponentStride)                                                                                     \
    X(userEntityIdUuidOff)                                                                                             \
    X(dimensionWeatherOff)                                                                                             \
    X(weatherRainTargetOff)                                                                                            \
    X(weatherLightningTargetOff)                                                                                       \
    X(serverLevelSubTickSlot)                                                                                          \
    X(sceneStackGetTopScreenNameSlot)                                                                                  \
    X(ciGetCurrentSceneStackSlot)                                                                                      \
    X(sceneStackSchedulePopSlot)                                                                                       \
    X(sceneStackGetScheduledPopCountSlot)                                                                              \
    X(sceneStackIsOnSceneStackSlot)                                                                                    \
    X(levelFetchEntitySlot)                                                                                            \
    X(levelGetRuntimeEntitySlot)                                                                                       \
    X(levelGetRuntimeActorListSlot)                                                                                    \
    X(levelRuntimeActorMgrOff)                                                                                         \
    X(levelRuntimeActorListOff)                                                                                        \
    X(levelForEachPlayerSlot)                                                                                          \
    X(levelForEachPlayerConstSlot)                                                                                     \
    X(levelGetActiveUsersSlot)                                                                                         \
    X(levelGameplayUserMgrOff)                                                                                         \
    X(actorIsAliveSlot)                                                                                                \
    X(actorRemovedOff)                                                                                                 \
    X(actorTryCreateAddActorPacketSlot)                                                                                \
    X(blockSourceSetBlockSlot)                                                                                         \
    X(blockSourceSetExtraBlockSlot)                                                                                    \
    X(actorSetArmorSlot)                                                                                               \
    X(actorSetCarriedItemSlot)                                                                                         \
    X(actorSetOffhandSlotSlot)                                                                                         \
    X(dimGetBlockSourceSlot)                                                                                           \
    X(dimBlockSourceOff)                                                                                               \
    X(blockSourceGetBlockEntitySlot)                                                                                   \
    X(blockSourceClipParamsSlot)                                                                                       \
    X(blockSourceClipSlot)                                                                                             \
    X(blockSourceGetDimensionIdSlot)                                                                                   \
    X(blockSourceDimensionOff)                                                                                         \
    X(blockSourceGetLevelSlot)                                                                                         \
    X(blockSourceLevelOff)                                                                                             \
    X(blockSourceGetBlockSlot)                                                                                         \
    X(blockSourceGetExtraBlockSlot)                                                                                    \
    X(levelGetLevelIdSlot)                                                                                             \
    X(levelIdOff)                                                                                                      \
    X(levelGetBiomeRegistrySlot)                                                                                       \
    X(biomeRegistryVecOff)                                                                                             \
    X(biomeRainOff)                                                                                                    \
    X(actorGetPositionSlot)                                                                                            \
    X(actorStateVectorOff)                                                                                             \
    X(actorGetYawLeafSlot)                                                                                             \
    X(actorGetInterpolatedRotationSlot)                                                                                \
    X(actorRotationOff)                                                                                                \
    X(actorTeleportToSlot)                                                                                             \
    X(actorDimensionOff)                                                                                               \
    X(dimensionGetIdSlot)                                                                                              \
    X(dimensionIdOff)                                                                                                  \
    X(actorLerpMotionSlot)                                                                                             \
    X(lrLevelRendererPlayerOff)                                                                                        \
    X(lrcCameraPosUpdaterSlot)                                                                                         \
    X(lrcCameraPosOff)                                                                                                 \
    X(lrcCameraTargetPosOff)                                                                                           \
    X(lrpCameraPosOff)                                                                                                 \
    X(lrpCameraTargetPosOff)                                                                                           \
    X(lrpNegCameraTargetPosOff)                                                                                        \
    X(lrpViewMatrixOff)                                                                                                \
    X(lrpCameraForwardOff)                                                                                             \
    X(lrpCameraUpOff)                                                                                                  \
    X(lrpCameraUnderLiquidOff)                                                                                         \
    X(lrpPreRenderUpdateSlot)                                                                                          \
    X(lrcRenderSlot)                                                                                                   \
    X(optionsSetPlayerViewPerspectiveSlot)                                                                             \
    X(optionsGetPlayerViewPerspectiveSlot)                                                                             \
    X(optIdHideHud)                                                                                                    \
    X(optionsGetHideHudSlot)                                                                                           \
    X(optionsSetHideHudSlot)                                                                                           \
    X(appFocusStateFocusedVal)                                                                                         \
    X(optionIdEcoMode)                                                                                                 \
    X(mscTickSlot)                                                                                                     \
    X(smscTickSlot)                                                                                                    \
    X(mscScreenModelOff)                                                                                               \
    X(mgGameServerStartupOff)                                                                                          \
    X(mgGetLevelListCacheSlot)                                                                                         \
    X(mgLevelListCacheOff)                                                                                             \
    X(mgGetServerInstanceSlot)                                                                                         \
    X(mgServerInstanceOff)                                                                                             \
    X(mgIsInServerSlot)                                                                                                \
    X(llcDeleteLevelSlot)                                                                                              \
    X(llcRefreshLevelSlot)                                                                                             \
    X(llcHasLevelWithIdSlot)                                                                                           \
    X(llcGetBasePathSlot)                                                                                              \
    X(loopbackIsInitializedSlot)                                                                                       \
    X(loopbackSendSlot)                                                                                                \
    X(loopbackSendToServerSlot)                                                                                        \
    X(loopbackSendToClientSlot)                                                                                        \
    X(packetGetIdSlot)                                                                                                 \
    X(packetGetNameSlot)                                                                                               \
    X(packetGetSerializationModeSlot)                                                                                  \
    X(packetSetSerializationModeSlot)                                                                                  \
    X(packetWriteWithModeSlot)                                                                                         \
    X(packetWriteWithCtxSlot)                                                                                          \
    X(packetWriteSlot)                                                                                                 \
    X(packetReadWithCtxSlot)                                                                                           \
    X(packetReadWithCtxImplSlot)                                                                                       \
    X(packetReadSlot)                                                                                                  \
    X(packetReadImplSlot)                                                                                              \
    X(packetHandlerOff)                                                                                                \
    X(dispatcherHandleSlot)                                                                                            \
    X(necMovePlayerSlot)                                                                                               \
    X(necLevelChunkSlot)                                                                                               \
    X(necSetTimeSlot)                                                                                                  \
    X(necStartGameSlot)                                                                                                \
    X(necAddActorSlot)                                                                                                 \
    X(necAddPlayerSlot)                                                                                                \
    X(necPlayerAuthInputSlot)                                                                                          \
    X(lcnhPendingChunksSizeOff)                                                                                        \
    X(lcnhDeferredCallbacksSizeOff)                                                                                    \
    X(scTickSlot)                                                                                                      \
    X(scHandleEventSlot)                                                                                               \
    X(scBind4Slot)                                                                                                     \
    X(hscIsCreativeOff)                                                                                                \
    X(hscIsSpectatorOff)                                                                                               \
    X(msmLeaveScreenSlot)                                                                                              \
    X(theEndDimensionTickSlot)                                                                                         \
    X(theEndDimensionDragonFightOff)                                                                                   \
    X(tickTimeManagerClockCtrlOff)                                                                                     \
    X(tickTimeManagerClockRegistryOff)                                                                                 \
    X(worldClockRegistryKeysOff)                                                                                       \
    X(worldClockRegistryValuesOff)                                                                                     \
    X(worldClockStoppedFlagOff)                                                                                        \
    X(dimensionGetTimeOfDaySlot)                                                                                       \
    X(lrpTickRainSlot)                                                                                                 \
    X(containerIsStillValidSlot)                                                                                       \
    X(uiSceneRenderSlot)                                                                                               \
    X(screenViewCurrentTimeOff)                                                                                        \
    X(particleEngineInitializedOff)                                                                                    \
    X(particleEngineLastTickTimeOff)                                                                                   \
    X(mgGameRendererOff)                                                                                               \
    X(gameRendererLowFreqUIRenderOff)                                                                                  \
    X(ciSetThrottlingSlot)                                                                                             \
    X(ciThrottlingEnabledOff)                                                                                          \
    X(ciThrottlingTickFreqOff)                                                                                         \
    X(ciThrottlingRenderFreqOff)                                                                                       \
    X(lrParticleEngineOff)                                                                                             \
    X(lrParticleSystemEngineOff)                                                                                       \
    X(ssfUpdateThunkSlot)                                                                                              \
    X(ssfFmodSystemOff)                                                                                                \
    X(ssfUpdateSlot)                                                                                                   \
    X(ssfEnabledOff)                                                                                                   \
    X(ssfStreamPauseSlot)                                                                                              \
    X(ssfSetOutputDeviceSlot)                                                                                          \
    X(ssfEnableSlot)                                                                                                   \
    X(ssfLoadFromMemorySlot)                                                                                           \
    X(actorSpatialNetworkDataOff)                                                                                      \
    X(actorCategoriesOff)                                                                                              \
    X(actorGetRendererIdSlot)                                                                                          \
    X(actorRendererIdOff)                                                                                              \
    X(subChunkStride)                                                                                                  \
    X(mgGetResourcePackRepoSlot)                                                                                       \
    X(mgResourcePackRepoOff)                                                                                           \
    X(ciGetResourcePackRepoSlot)                                                                                       \
    X(rprRefreshPacksSlot)                                                                                             \
    X(rprIsResourcePackLoadedSlot)                                                                                     \
    X(rprAddWorldPackSourceSlot)                                                                                       \
    X(rprCurrentWorldPathOff)                                                                                          \
    X(rprAddWorldResourcePacksSlot)                                                                                    \
    X(rprRemovePacksLoadedFromWorldSlot)                                                                               \
    X(bgfxGlSubmitSlot)                                                                                                \
    X(bgfxRenderFrameResolutionOff)                                                                                    \
    X(bgfxRenderFrameWidthOff)                                                                                         \
    X(mgSetRenderingSizeSlot)                                                                                          \
    X(mgSetUiSizeSlot)                                                                                                 \
    X(ciGetViewportInfoSlot)                                                                                           \
    X(ciSetViewportInfoSlot)                                                                                           \
    X(ciViewportInfoOff)                                                                                               \
    X(bgfxRenderFrameFlagsOff)                                                                                         \
    X(bgfxGlBackBufferFboOff)                                                                                          \
    X(bgfxGlMsaaBackBufferFboOff)                                                                                      \
    X(bgfxRenderFrameHeightOff)                                                                                        \
    X(mobEffectDurationOff)                                                                                            \
    X(playerItemInUseOff)                                                                                              \
    X(uiRenderContextFillRectSlot)                                                                                     \
    X(clientGuiScaleSizeSlot)                                                                                          \
    X(screenMetricsOff)                                                                                                \
    X(screenMetricsSizeOff)                                                                                            \
    X(levelGetMapSavedDataSlot)                                                                                        \
    X(mapItemSavedDataColorsOff)                                                                                       \
    X(sceneClearPassNameArgIndex)

// Share the optional world fields across anchor counts, JSON sections and the text summary.
#define PLAYBACK_WORLD_VAS(X)                                                                                          \
    X(networkChunkSourceGetExistingChunkVa)                                                                            \
    X(networkChunkSourceGetStorageVa)                                                                                  \
    X(clientLevelQueueSubChunkPacketVa)                                                                                \
    X(clientLevelOnSubChunkLoadedVa)                                                                                   \
    X(levelOnSubChunkLoadedVa)                                                                                         \
    X(levelChunkRecomputeHeightMapVa)                                                                                  \
    X(levelRendererGetRenderChunkCoordinatorVa)                                                                        \
    X(renderChunkCoordinatorOnAreaChangedVa)                                                                           \
    X(renderChunkCoordinatorSetDirtyVa)                                                                                \
    X(levelGetBlockDefinitionsVa)                                                                                      \
    X(digestServerBlockPropertiesVa)                                                                                   \
    X(levelInitBlockDefsVa)                                                                                            \
    X(levelInitFromDefsVa)                                                                                             \
    X(bdgRegisterDataDrivenOneVa)                                                                                      \
    X(bdgInitFromDefOneVa)                                                                                             \
    X(btrSingletonVa)                                                                                                  \
    X(btrForEachBlockTypeVa)                                                                                           \
    X(btrLookupByNameVa)                                                                                               \
    X(btrFinalizeStorageVa)                                                                                            \
    X(blockTypeCreatePermsVa)                                                                                          \
    X(levelGetBlockPaletteVa)                                                                                          \
    X(blockPaletteInitFromDefsVa)                                                                                      \
    X(blockPaletteCacheCompDataVa)                                                                                     \
    X(blockCacheCompDataVa)                                                                                            \
    X(geometryLoadModelPackSyncVa)                                                                                     \
    X(ciGetGeometryGroupVa)                                                                                            \
    X(ciGetResourcePackMgrVa)                                                                                          \
    X(rpmLoadVa)                                                                                                       \
    X(packGetResourceVa)                                                                                               \
    X(blockMatInstCtorVa)                                                                                              \
    X(blockTypeFinalizeVa)                                                                                             \
    X(itemRegistryPacketWriteVa)                                                                                       \
    X(itemRegistryPacketBuildVa)                                                                                       \
    X(itemDataFromRegistryVa)                                                                                          \
    X(cnhHandleItemRegistryPacketVa)                                                                                   \
    X(itemRegistryApplyVa)                                                                                             \
    X(dimensionDataPacketWriteVa)                                                                                      \
    X(cnhHandleDimensionDataPacketVa)                                                                                  \
    X(dimensionDefGroupLookupVa)                                                                                       \
    X(dimensionDefGroupInsertVa)                                                                                       \
    X(dimensionManagerRegisterVa)                                                                                      \
    X(dimensionManagerRegisterFactoryVa)                                                                               \
    X(subChunkSerializeVa)                                                                                             \
    X(subChunkNetworkBlockWriteCbVa)                                                                                   \
    X(vtableVarIntDataOutput)                                                                                          \
    X(subChunkDeserializeVa)                                                                                           \
    X(subChunkIsPlaceHolderVa)                                                                                         \
    X(placeholderBlockLookupVa)                                                                                        \
    X(placeholderBlockRegVa)                                                                                           \
    X(placeholderBlockNameVa)                                                                                          \
    X(subChunkIsUniformVa)                                                                                             \
    X(levelChunkSerializeBiomesVa)                                                                                     \
    X(levelChunkSerializeBorderBlocksVa)                                                                               \
    X(levelChunkSerializeBlockEntitiesVa)                                                                              \
    X(levelChunkSerializeSubChunkBlockEntitiesVa)                                                                      \
    X(levelChunkPopulateHeightMapVa)                                                                                   \
    X(blockPaletteGetBlockVa)                                                                                          \
    X(blockGetSerializationIdVa)                                                                                       \
    X(compoundTagWriteVa)                                                                                              \
    X(nbtIoWriteVa)                                                                                                    \
    X(itemStackBaseSaveVa)                                                                                             \
    X(screenContextSetFrameAlphaVa)                                                                                    \
    X(screenContextGetFrameAlphaVa)                                                                                    \
    X(matrixStackGetTopVa)                                                                                             \
    X(cameraUpdateVa)                                                                                                  \
    X(inGamePlayScreenRenderVa)                                                                                        \
    X(inGamePlayScreenRenderLevelVa)                                                                                   \
    X(inGamePlayScreenShouldRenderItemInHandVa)                                                                        \
    X(inGamePlayScreenRenderItemInHandVa)                                                                              \
    X(itemInHandRendererRenderVa)                                                                                      \
    X(actorSetNameTagVa)                                                                                               \
    X(playerGetSkinVa)                                                                                                 \
    X(playerUpdateSkinVa)                                                                                              \
    X(playerGetSuppliesVa)                                                                                             \
    X(playerInventorySelectSlotVa)                                                                                     \
    X(playerGetGameTypeVa)                                                                                             \
    X(gameTypeComponentReadVa)                                                                                         \
    X(ssfPlayAtVa)                                                                                                     \
    X(fmodChannelSet3DAttributesPltVa)                                                                                 \
    X(fmodSoundSet3DMinMaxDistancePltVa)                                                                               \
    X(animCompInvalidateVa)                                                                                            \
    X(playerSetFirstPersonAnimFlagVa)                                                                                  \
    X(playerIsUsingItemVa)                                                                                             \
    X(itemStackIsNullVa)                                                                                               \
    X(playerInvGetSelectedItemVa)                                                                                      \
    X(itemStackGetMaxUseDurationVa)                                                                                    \
    X(playerStartUsingItemVa)                                                                                          \
    X(playerStopUsingItemVa)                                                                                           \
    X(oreUiRouterPushRouteVa)                                                                                          \
    X(openPauseMenuVa)                                                                                                 \
    X(appPlatformGetFocusStateVa)                                                                                      \
    X(optionsSetEcoModeVa)                                                                                             \
    X(optionsGetEcoModeVa)

#define PLAYBACK_WORLD_SHORT_SLOTS(X)                                                                                  \
    X(networkChunkSourceGetExistingChunkSlot)                                                                          \
    X(networkChunkSourceGetStorageSlot)                                                                                \
    X(clientLevelOnSubChunkLoadedSlot)                                                                                 \
    X(renderChunkCoordinatorOnAreaChangedSlot)                                                                         \
    X(cnhHandleItemRegistryPacketSlot)                                                                                 \
    X(levelGetItemRegistrySlot)                                                                                        \
    X(cnhHandleDimensionDataPacketSlot)                                                                                \
    X(blockPaletteIsHashedSlot)                                                                                        \
    X(blockPaletteGetBlockSlot)

#define PLAYBACK_WORLD_FULL_SLOTS(X)                                                                                   \
    X(levelGetBlockPaletteSlot)                                                                                        \
    X(levelInitBlockDefsSlot)                                                                                          \
    X(levelInitFromDefsSlot)                                                                                           \
    X(ciGetGeometryGroupSlot)                                                                                          \
    X(ciGetResourcePackMgrSlot)                                                                                        \
    X(rpmLoadSlot)                                                                                                     \
    X(compoundTagWriteSlot)                                                                                            \
    X(inventoryGetItemSlot)                                                                                            \
    X(inventorySetItemSlot)                                                                                            \
    X(playerSetGameTypeSlot)                                                                                           \
    X(levelGetDefaultGameTypeSlot)                                                                                     \
    X(ssfPlayAtSlot)                                                                                                   \
    X(appPlatformGetFocusStateSlot)                                                                                    \
    X(optionsSetEcoModeSlot)                                                                                           \
    X(optionsGetEcoModeSlot)

#define PLAYBACK_WORLD_OFFSETS(X)                                                                                      \
    X(dimensionChunkSourceOff)                                                                                         \
    X(networkChunkSourceStorageOff)                                                                                    \
    X(clientLevelSubChunkManagerOff)                                                                                   \
    X(levelChunkLoadStateOff)                                                                                          \
    X(levelChunkIsEmptyClientChunkOff)                                                                                 \
    X(levelChunkSubChunksOff)                                                                                          \
    X(levelChunkBlockEntitiesOff)                                                                                      \
    X(levelRendererCoordinatorMapOff)                                                                                  \
    X(levelRendererCameraRendererOff)                                                                                  \
    X(renderChunkCoordinatorDimTypeOff)                                                                                \
    X(levelBlockDefinitionsOff)                                                                                        \
    X(startGamePayloadOff)                                                                                             \
    X(startGameBlockPropertiesOff)                                                                                     \
    X(blockPropertyStride)                                                                                             \
    X(blockPropertyTagOff)                                                                                             \
    X(bdgBlockDefsListHeadOff)                                                                                         \
    X(blockDefNameOff)                                                                                                 \
    X(blockTypeNameOff)                                                                                                \
    X(blockTypePermsOff)                                                                                               \
    X(blockPaletteFromRuntimeIdOff)                                                                                    \
    X(rpmStackOff)                                                                                                     \
    X(packInstanceStride)                                                                                              \
    X(packInstancePackOff)                                                                                             \
    X(packInstanceSubpackIdxOff)                                                                                       \
    X(blockDefBaseComponentsOff)                                                                                       \
    X(blockTypeComponentsOff)                                                                                          \
    X(blockComponentsOff)                                                                                              \
    X(bcsAllowModifyingOff)                                                                                            \
    X(bcsAllowReplacementOff)                                                                                          \
    X(itemRegistryPacketItemsOff)                                                                                      \
    X(dimensionManagerDefGroupOff)                                                                                     \
    X(cnhDimensionDefGroupOff)                                                                                         \
    X(dimensionHeightRangeOff)                                                                                         \
    X(subChunkBlocksOff)                                                                                               \
    X(subChunkStateOff)                                                                                                \
    X(subChunkAbsoluteIndexOff)                                                                                        \
    X(levelChunkHeightMapOff)                                                                                          \
    X(levelDimensionMgrPtrOff)                                                                                         \
    X(levelDimensionMgrSubOff)                                                                                         \
    X(dimensionManagerFactoryOff)                                                                                      \
    X(levelBlockPaletteOff)                                                                                            \
    X(blockPaletteSeqVecOff)                                                                                           \
    X(blockSerializationIdOff)                                                                                         \
    X(blockSerializationIdHashForNetworkOff)                                                                           \
    X(weatherFogLevelOff)                                                                                              \
    X(screenContextFrameAlphaOff)                                                                                      \
    X(screenContextFrameAlphaIdxOff)                                                                                   \
    X(playerSkinOff)                                                                                                   \
    X(playerClientSubIdOff)                                                                                            \
    X(playerSuppliesOff)                                                                                               \
    X(playerInventorySelectedOff)                                                                                      \
    X(playerInventoryContainerOff)                                                                                     \
    X(itemInUsePayloadOff)                                                                                             \
    X(itemInUseStride)                                                                                                 \
    X(itemInUseItemOff)                                                                                                \
    X(itemInUseDurationOff)                                                                                            \
    X(playerFirstPersonAnimFlagOff)                                                                                    \
    X(actorGetAnimCompSlotOff)                                                                                         \
    X(animCompChildrenOff)                                                                                             \
    X(animCompChildStride)                                                                                             \
    X(animCompChildPtrOff)                                                                                             \
    X(animCompStampOff)                                                                                                \
    X(suppliesGateOff)                                                                                                 \
    X(suppliesContainerOff)                                                                                            \
    X(suppliesSelectedSlotOff)                                                                                         \
    X(containerGetItemSlotOff)                                                                                         \
    X(itemGetMaxUseDurationSlotOff)

#define PLAYBACK_WORLD_READINESS(X)                                                                                    \
    X(hasChunkSourceAnchors)                                                                                           \
    X(hasPendingChunkLoadsAnchors)                                                                                     \
    X(hasChunkDirtyAnchors)                                                                                            \
    X(hasSubChunkRequestAnchors)                                                                                       \
    X(hasRegistryAnchors)                                                                                              \
    X(hasCustomBlockRegistrationAnchors)                                                                               \
    X(hasCustomBlockGeometryPreloadAnchors)                                                                            \
    X(hasCustomBlockVisualSynthesisAnchors)                                                                            \
    X(hasIdleGuardAnchors)                                                                                             \
    X(hasSceneStackHooks)                                                                                              \
    X(hasEcoModeAnchors)                                                                                               \
    X(hasDimensionProfileAnchors)                                                                                      \
    X(hasChunkSerializationAnchors)                                                                                    \
    X(hasDimensionManagerAnchors)                                                                                      \
    X(hasPersistentNbtExtractAnchors)                                                                                  \
    X(hasWeatherFogAnchors)                                                                                            \
    X(hasFrameAlphaAnchors)                                                                                            \
    X(hasCameraRollAnchors)                                                                                            \
    X(hasFirstPersonHandsAnchors)                                                                                      \
    X(hasObserverSkinHudAnchors)                                                                                       \
    X(hasItemInUseComponentAnchors)                                                                                    \
    X(hasAnimCompInvalidateAnchors)                                                                                    \
    X(hasPlayerUseSyncAnchors)

struct AnchorRow {
    std::string_view name;
    bool (*resolved)(AndroidGameAnchors const&) noexcept;
};

#define PLAYBACK_PTR_ROW(field) {#field, [](AndroidGameAnchors const& a) noexcept { return a.field != 0; }},
#define PLAYBACK_SIG_ROW(field) {#field, [](AndroidGameAnchors const& a) noexcept { return a.field != -1; }},

constexpr AnchorRow kAnchorRows[] = {
    PLAYBACK_PTR_ROW(levelChunkStateLoadedVal)
    PLAYBACK_WORLD_VAS(PLAYBACK_PTR_ROW) PLAYBACK_WORLD_SHORT_SLOTS(PLAYBACK_SIG_ROW)
    PLAYBACK_WORLD_FULL_SLOTS(PLAYBACK_SIG_ROW) PLAYBACK_WORLD_OFFSETS(PLAYBACK_SIG_ROW)
        PLAYBACK_ANCHOR_PTR_FIELDS(PLAYBACK_PTR_ROW) PLAYBACK_ANCHOR_INT_FIELDS(PLAYBACK_SIG_ROW){
                                                                                                  "containerIsStillValidVas",
                                                                                                  [](AndroidGameAnchors const& a) noexcept { return !a.containerIsStillValidVas.empty(); }
        },
};

#undef PLAYBACK_PTR_ROW
#undef PLAYBACK_SIG_ROW

#undef PLAYBACK_ANCHOR_PTR_FIELDS
#undef PLAYBACK_ANCHOR_INT_FIELDS

} // namespace

namespace anchors_detail {

void logAnchorStats(AndroidGameAnchors const& anchors) {
#ifdef PLAYBACK_OFFLINE_ELF_LOADER
    (void)anchors;
#else
    auto& ctx = game::activeContext();
    AnchorSummary const summary = summarizeAnchors(anchors);
    playback::log::info(
        ctx,
        "[AnchorStats] total={} resolved={} missing={}",
        summary.total,
        summary.resolved,
        summary.total - summary.resolved
    );

    constexpr size_t kLineCap = 240;
    std::string      line     = "[AnchorStats] missing: ";
    bool             any      = false;
    for (std::string_view const name : summary.missing) {
        size_t const extra = name.size() + (any ? 1u : 0u);
        if (line.size() + extra > kLineCap && any) {
            playback::log::info(ctx, line);
            line = "[AnchorStats] missing: ";
            any  = false;
        }
        if (any) line.push_back(',');
        line.append(name);
        any = true;
    }
    if (any || summary.missing.empty()) playback::log::info(ctx, line);
#endif
}

} // namespace anchors_detail

AnchorSummary summarizeAnchors(AndroidGameAnchors const& anchors) {
    AnchorSummary summary;
    summary.total = std::size(kAnchorRows);
    summary.missing.reserve(summary.total);
    for (AnchorRow const& row : kAnchorRows) {
        // Intentionally unresolved (header): the dimension id is a DimensionTypeComponent, not an
        // Actor field. Keep the field, but do not count it as a missing anchor.
        if (row.name == "actorDimensionOff") {
            --summary.total;
            continue;
        }
        // Mutually-exclusive else-if fallback rows in ResolveEntitiesRender.cpp are only populated
        // when their paired primary VA is unresolved.
        if ((row.name == "playerFirstPersonAnimFlagOff" && anchors.playerSetFirstPersonAnimFlagVa != 0)
            || (row.name == "itemStackIsNullVa" && anchors.playerIsUsingItemVa != 0)
            || ((row.name == "suppliesGateOff" || row.name == "suppliesContainerOff"
                 || row.name == "suppliesSelectedSlotOff" || row.name == "containerGetItemSlotOff")
                && anchors.playerInvGetSelectedItemVa != 0)
            || (row.name == "itemGetMaxUseDurationSlotOff" && anchors.itemStackGetMaxUseDurationVa != 0)) {
            --summary.total;
            continue;
        }
        if (row.resolved(anchors)) {
            ++summary.resolved;
        } else {
            summary.missing.push_back(row.name);
        }
    }
    return summary;
}

std::string AndroidGameAnchors::toJson() const {
    using anchors_detail::formatRvaHex;
    using anchors_detail::formatSignedHex;
    using anchors_detail::jsonEscape;

    std::ostringstream os;
    os << "{\n";
    os << "  \"mcpeFound\": " << (mcpeFound ? "true" : "false") << ",\n";
    os << "  \"mcpePath\": \"" << jsonEscape(mcpePath) << "\",\n";
    os << "  \"buildIdHex\": \"" << jsonEscape(buildIdHex) << "\",\n";
    os << "  \"majorLine\": \"" << jsonEscape(majorLine) << "\",\n";
    os << "  \"imageSize\": " << imageSize << ",\n";
    os << "  \"resolveMs\": " << resolveMs << ",\n";
    os << "  \"hasCoreCameraHooks\": " << (hasCoreCameraHooks() ? "true" : "false") << ",\n";
    os << "  \"hasPacketHooks\": " << (hasPacketHooks() ? "true" : "false") << ",\n";
    os << "  \"hasPacketReplayHooks\": " << (hasPacketReplayHooks() ? "true" : "false") << ",\n";
    os << "  \"phase1PacketLayouts\": " << (hasPhase1PacketLayouts() ? "true" : "false") << ",\n";
    os << "  \"phase2PacketLayouts\": " << (hasPhase2PacketLayouts() ? "true" : "false") << ",\n";
    os << "  \"hasWorldLaunchHooks\": " << (hasWorldLaunchHooks() ? "true" : "false") << ",\n";
    os << "  \"levelSettingsLaunchLayout\": " << (packets.hasLevelSettingsLaunchLayout() ? "true" : "false") << ",\n";
    os << "  \"levelSettingsSeedOff\": " << packets.levelSettingsSeedOff << ",\n";
    os << "  \"levelSettingsGameTypeOff\": " << packets.levelSettingsGameTypeOff << ",\n";
    os << "  \"levelSettingsForceGameTypeOff\": " << packets.levelSettingsForceGameTypeOff << ",\n";
    os << "  \"levelSettingsGeneratorOff\": " << packets.levelSettingsGeneratorOff << ",\n";
    os << "  \"levelSettingsImmutableWorldOff\": " << packets.levelSettingsImmutableWorldOff << ",\n";
    os << "  \"levelSettingsMultiplayerIntentOff\": " << packets.levelSettingsMultiplayerIntentOff << ",\n";
    os << "  \"levelSettingsLanBroadcastIntentOff\": " << packets.levelSettingsLanBroadcastIntentOff << ",\n";
    os << "  \"levelSettingsDaylightCycleOff\": " << packets.levelSettingsDaylightCycleOff << ",\n";
    os << "  \"levelSettingsDisablePlayerInteractionsOff\": " << packets.levelSettingsDisablePlayerInteractionsOff
       << ",\n";
    os << "  \"levelSettingsDefaultSpawnOff\": " << packets.levelSettingsDefaultSpawnOff << ",\n";
    os << "  \"mobEquipmentRuntimeIdOff\": " << packets.mobEquipmentRuntimeIdOff << ",\n";
    os << "  \"mobEquipmentSelectedSlotOff\": " << packets.mobEquipmentSelectedSlotOff << ",\n";
    os << "  \"mobEquipmentContainerIdOff\": " << packets.mobEquipmentContainerIdOff << ",\n";
    os << "  \"lcnhPendingChunksSizeOff\": " << lcnhPendingChunksSizeOff << ",\n";
    os << "  \"lcnhDeferredCallbacksSizeOff\": " << lcnhDeferredCallbacksSizeOff << ",\n";
    os << "  \"hasWorldTimeHooks\": " << (hasWorldTimeHooks() ? "true" : "false") << ",\n";
    os << "  \"hasLevelSimPauseHooks\": " << (hasLevelSimPauseHooks() ? "true" : "false") << ",\n";
    os << "  \"hasLocalDimensionHooks\": " << (hasLocalDimensionHooks() ? "true" : "false") << ",\n";
    os << "  \"hasDimensionTeleportHooks\": " << (hasDimensionTeleportHooks() ? "true" : "false") << ",\n";
    os << "  \"hasDimensionAckHooks\": " << (hasDimensionAckHooks() ? "true" : "false") << ",\n";
    os << "  \"hasDimensionTransitionScreenHooks\": " << (hasDimensionTransitionScreenHooks() ? "true" : "false")
       << ",\n";
    os << "  \"hasSeekFreezeHooks\": " << (hasSeekFreezeHooks() ? "true" : "false") << ",\n";
    os << "  \"hasScreenPreviewHooks\": " << (hasScreenPreviewHooks() ? "true" : "false") << ",\n";
    os << "  \"hasBlockRaycastHooks\": " << (hasBlockRaycastHooks() ? "true" : "false") << ",\n";
    os << "  \"hasPersistentBlockHooks\": " << (hasPersistentBlockHooks() ? "true" : "false") << ",\n";
    os << "  \"hasPersistentItemHooks\": " << (hasPersistentItemHooks() ? "true" : "false") << ",\n";
    os << "  \"hasActorEnumerationAnchors\": " << (hasActorEnumerationAnchors() ? "true" : "false") << ",\n";
#define PLAYBACK_JSON_READY(method) os << "  \"" #method "\": " << (method() ? "true" : "false") << ",\n";
    PLAYBACK_WORLD_READINESS(PLAYBACK_JSON_READY)
    os << "  \"levelChunkStateLoadedVal\": " << static_cast<unsigned>(levelChunkStateLoadedVal) << ",\n";
    os << "  \"itemInUseTypeHash\": " << itemInUseTypeHash << ",\n";
#undef PLAYBACK_JSON_READY
    os << "  \"hasItemRegistryScopeAnchors\": " << (hasItemRegistryScopeAnchors() ? "true" : "false") << ",\n";
    os << "  \"hasExportFrameHooks\": " << (hasExportFrameHooks() ? "true" : "false") << ",\n";
    os << "  \"hasSolidSkyHooks\": " << (hasSolidSkyHooks() ? "true" : "false") << ",\n";
    os << "  \"hasParticleClearHooks\": " << (hasParticleClearHooks() ? "true" : "false") << ",\n";
    os << "  \"hasRenderChunkHooks\": " << (hasRenderChunkHooks() ? "true" : "false") << ",\n";
    os << "  \"hasFmodNrtHooks\": " << (hasFmodNrtHooks() ? "true" : "false") << ",\n";
    os << "  \"hasFullFmodExportHooks\": " << (hasFullFmodExportHooks() ? "true" : "false") << ",\n";
    os << "  \"hasEntityRenderHooks\": " << (hasEntityRenderHooks() ? "true" : "false") << ",\n";
    os << "  \"hasParticleRenderHooks\": " << (hasParticleRenderHooks() ? "true" : "false") << ",\n";
    os << "  \"hasSubChunkDirectHooks\": " << (hasSubChunkDirectHooks() ? "true" : "false") << ",\n";
    os << "  \"hasResourcePackRepoHooks\": " << (hasResourcePackRepoHooks() ? "true" : "false") << ",\n";
    os << "  \"bgfxExportResizeReady\": " << (bgfxExportResizeReady() ? "true" : "false") << ",\n";
    os << "  \"bgfxOffscreenExportReady\": " << (bgfxOffscreenExportReady() ? "true" : "false") << ",\n";
    os << "  \"exportViewportReady\": " << (exportViewportReady() ? "true" : "false") << ",\n";
    os << "  \"mgSetUiSizeTakesScale\": " << (mgSetUiSizeTakesScale ? "true" : "false") << ",\n";
    os << "  \"levelChunkSerializeBiomesIsClosure\": " << (levelChunkSerializeBiomesIsClosure ? "true" : "false")
       << ",\n";
    os << "  \"playerStartUsingItemHasSource\": " << (playerStartUsingItemHasSource ? "true" : "false") << ",\n";
    os << "  \"suppliesGateSkipIfNonZero\": " << (suppliesGateSkipIfNonZero ? "true" : "false") << ",\n";
    os << "  \"btrLookupReturnsSret\": " << (btrLookupReturnsSret ? "true" : "false") << ",\n";
    os << "  \"packGetResourceUsesStringView\": " << (packGetResourceUsesStringView ? "true" : "false") << ",\n";
    os << "  \"blockMatInstInitUsesCtx\": " << (blockMatInstInitUsesCtx ? "true" : "false") << ",\n";
    os << "  \"optIdHideHud\": " << optIdHideHud << ",\n";
    os << "  \"appFocusStateFocusedVal\": " << appFocusStateFocusedVal << ",\n";
    os << "  \"optionIdEcoMode\": " << optionIdEcoMode << ",\n";
    os << "  \"vtables\": {\n";
    os << "    \"ClientInstance\": " << formatRvaHex(vtableClientInstance, loadBias) << ",\n";
    os << "    \"MinecraftGame\": " << formatRvaHex(vtableMinecraftGame, loadBias) << ",\n";
    os << "    \"Minecraft\": " << formatRvaHex(vtableMinecraft, loadBias) << ",\n";
    os << "    \"Level\": " << formatRvaHex(vtableLevel, loadBias) << ",\n";
    os << "    \"ServerLevel\": " << formatRvaHex(vtableServerLevel, loadBias) << ",\n";
    os << "    \"MultiPlayerLevel\": " << formatRvaHex(vtableMultiPlayerLevel, loadBias) << ",\n";
    os << "    \"Dimension\": " << formatRvaHex(vtableDimension, loadBias) << ",\n";
    os << "    \"TheEndDimension\": " << formatRvaHex(vtableTheEndDimension, loadBias) << ",\n";
    os << "    \"LocalPlayer\": " << formatRvaHex(vtableLocalPlayer, loadBias) << ",\n";
    os << "    \"Player\": " << formatRvaHex(vtablePlayer, loadBias) << ",\n";
    os << "    \"ServerPlayer\": " << formatRvaHex(vtableServerPlayer, loadBias) << ",\n";
    os << "    \"Actor\": " << formatRvaHex(vtableActor, loadBias) << ",\n";
    os << "    \"SceneStack\": " << formatRvaHex(vtableSceneStack, loadBias) << ",\n";
    os << "    \"BlockSource\": " << formatRvaHex(vtableBlockSource, loadBias) << ",\n";
    os << "    \"StringByteInput\": " << formatRvaHex(vtableStringByteInput, loadBias) << ",\n";
    os << "    \"CompoundTag\": " << formatRvaHex(vtableCompoundTag, loadBias) << ",\n";
    os << "    \"vtableInventory\": " << formatRvaHex(vtableInventory, loadBias) << ",\n";
    os << "    \"ItemStack\": " << formatRvaHex(vtableItemStack, loadBias) << ",\n";
    os << "    \"ItemStackBase\": " << formatRvaHex(vtableItemStackBase, loadBias) << ",\n";
    os << "    \"Options\": " << formatRvaHex(vtableOptions, loadBias) << ",\n";
    os << "    \"LevelRenderer\": " << formatRvaHex(vtableLevelRenderer, loadBias) << ",\n";
    os << "    \"LevelRendererPlayer\": " << formatRvaHex(vtableLevelRendererPlayer, loadBias) << ",\n";
    os << "    \"LevelRendererCamera\": " << formatRvaHex(vtableLevelRendererCamera, loadBias) << ",\n";
    os << "    \"LoopbackPacketSender\": " << formatRvaHex(vtableLoopbackPacketSender, loadBias) << ",\n";
    os << "    \"ReadOnlyBinaryStream\": " << formatRvaHex(vtableReadOnlyBinaryStream, loadBias) << ",\n";
    os << "    \"BinaryStream\": " << formatRvaHex(vtableBinaryStream, loadBias) << ",\n";
    os << "    \"NetEventCallback\": " << formatRvaHex(vtableNetEventCallback, loadBias) << ",\n";
    os << "    \"ClientNetworkHandler\": " << formatRvaHex(vtableClientNetworkHandler, loadBias) << ",\n";
    os << "    \"SoundSystemFMOD\": " << formatRvaHex(vtableSoundSystemFMOD, loadBias) << ",\n";
    os << "    \"BgfxRendererContextGL\": " << formatRvaHex(vtableBgfxRendererContextGL, loadBias) << ",\n";
    os << "    \"MinecraftScreenController\": " << formatRvaHex(vtableMinecraftScreenController, loadBias) << ",\n";
    os << "    \"StartMenuScreenController\": " << formatRvaHex(vtableStartMenuScreenController, loadBias) << ",\n";
    os << "    \"ScreenController\": " << formatRvaHex(vtableScreenController, loadBias) << ",\n";
    os << "    \"PauseScreenController\": " << formatRvaHex(vtablePauseScreenController, loadBias) << ",\n";
    os << "    \"HudScreenController\": " << formatRvaHex(vtableHudScreenController, loadBias) << ",\n";
    os << "    \"MinecraftScreenModel\": " << formatRvaHex(vtableMinecraftScreenModel, loadBias) << ",\n";
    os << "    \"MinecraftGameServerStartup\": " << formatRvaHex(vtableMinecraftGameServerStartup, loadBias) << ",\n";
    os << "    \"LevelListCache\": " << formatRvaHex(vtableLevelListCache, loadBias) << ",\n";
    os << "    \"RemotePlayer\": " << formatRvaHex(vtableRemotePlayer, loadBias) << ",\n";
    os << "    \"ActorRenderDispatcher\": " << formatRvaHex(vtableActorRenderDispatcher, loadBias) << ",\n";
    os << "    \"ContainerScreenController\": " << formatRvaHex(vtableContainerScreenController, loadBias) << ",\n";
    os << "    \"UIScene\": " << formatRvaHex(vtableUIScene, loadBias) << ",\n";
    os << "    \"ParticleEngine\": " << formatRvaHex(vtableParticleEngine, loadBias) << ",\n";
    os << "    \"ParticleSystemEngine\": " << formatRvaHex(vtableParticleSystemEngine, loadBias) << ",\n";
    os << "    \"ResourcePackRepository\": " << formatRvaHex(vtableResourcePackRepository, loadBias) << ",\n";
    os << "    \"BlockMatInstDesc\": " << formatRvaHex(vtableBlockMatInstDesc, loadBias) << ",\n";
    os << "    \"AppPlatform\": " << formatRvaHex(vtableAppPlatform, loadBias) << ",\n";
    os << "    \"AppPlatform_android\": " << formatRvaHex(vtableAppPlatformAndroid, loadBias) << "\n";
    os << "  },\n";
    os << "  \"slots\": {\n";
    auto emitSlot = [&](std::string_view name, int32_t slot) {
        name.remove_suffix(std::string_view("Slot").size());
        os << "    \"" << name << "\": " << slot << ",\n";
    };
#define PLAYBACK_JSON_SLOT(field) emitSlot(#field, field);
    PLAYBACK_WORLD_SHORT_SLOTS(PLAYBACK_JSON_SLOT)
#undef PLAYBACK_JSON_SLOT
#define PLAYBACK_JSON_FULL_SLOT(field) if (field >= 0) os << "    \"" #field "\": " << field << ",\n";
    PLAYBACK_WORLD_FULL_SLOTS(PLAYBACK_JSON_FULL_SLOT)
#undef PLAYBACK_JSON_FULL_SLOT
    os << "    \"ciUpdate\": " << ciUpdateSlot << ",\n";
    os << "    \"ciGetLocalPlayer\": " << ciGetLocalPlayerSlot << ",\n";
    os << "    \"ciGetMinecraftGame\": " << ciGetMinecraftGameSlot << ",\n";
    os << "    \"ciGetLevel\": " << ciGetLevelSlot << ",\n";
    os << "    \"ciGetOptions\": " << ciGetOptionsSlot << ",\n";
    os << "    \"ciGetLevelRenderer\": " << ciGetLevelRendererSlot << ",\n";
    os << "    \"ciSetCameraEntity\": " << ciSetCameraEntitySlot << ",\n";
    os << "    \"ciGetCameraEntity\": " << ciGetCameraEntitySlot << ",\n";
    os << "    \"ciIsInGame\": " << ciIsInGameSlot << ",\n";
    os << "    \"ciIsShowingMenu\": " << ciIsShowingMenuSlot << ",\n";
    os << "    \"ciIsProgressScreen\": " << ciIsProgressScreenSlot << ",\n";
    os << "    \"ciIsWorldLoadingProgressScreen\": " << ciIsWorldLoadingProgressScreenSlot << ",\n";
    os << "    \"ciRequestLeaveGame\": " << ciRequestLeaveGameSlot << ",\n";
    os << "    \"mcSetSimTimePause\": " << mcSetSimTimePauseSlot << ",\n";
    os << "    \"mcSetSimTimeScale\": " << mcSetSimTimeScaleSlot << ",\n";
    os << "    \"mcGetSimPaused\": " << mcGetSimPausedSlot << ",\n";
    os << "    \"levelTick\": " << levelTickSlot << ",\n";
    os << "    \"levelSetTime\": " << levelSetTimeSlot << ",\n";
    os << "    \"levelSetSimPaused\": " << levelSetSimPausedSlot << ",\n";
    os << "    \"clientLevelGetDimension\": " << clientLevelGetDimensionSlot << ",\n";
    os << "    \"serverPlayerSlotCount\": " << serverPlayerSlotCount << ",\n";
    os << "    \"serverLevelGetOrCreateDimension\": " << serverLevelGetOrCreateDimensionSlot << ",\n";
    os << "    \"serverLevelGetPlayerByUuid\": " << serverLevelGetPlayerByUuidSlot << ",\n";
    os << "    \"serverPlayerChangeDimension\": " << serverPlayerChangeDimensionSlot << ",\n";
    os << "    \"levelRequestPlayerChangeDimension\": " << levelRequestPlayerChangeDimensionSlot << ",\n";
    os << "    \"serverLevelSubTick\": " << serverLevelSubTickSlot << ",\n";
    os << "    \"sceneStackGetTopScreenName\": " << sceneStackGetTopScreenNameSlot << ",\n";
    os << "    \"ciGetCurrentSceneStack\": " << ciGetCurrentSceneStackSlot << ",\n";
    os << "    \"sceneStackSchedulePop\": " << sceneStackSchedulePopSlot << ",\n";
    os << "    \"sceneStackGetScheduledPopCount\": " << sceneStackGetScheduledPopCountSlot << ",\n";
    os << "    \"sceneStackIsOnSceneStack\": " << sceneStackIsOnSceneStackSlot << ",\n";
    os << "    \"levelFetchEntity\": " << levelFetchEntitySlot << ",\n";
    os << "    \"levelGetRuntimeEntity\": " << levelGetRuntimeEntitySlot << ",\n";
    os << "    \"levelGetRuntimeActorList\": " << levelGetRuntimeActorListSlot << ",\n";
    os << "    \"levelForEachPlayer\": " << levelForEachPlayerSlot << ",\n";
    os << "    \"levelForEachPlayerConst\": " << levelForEachPlayerConstSlot << ",\n";
    os << "    \"levelGetActiveUsers\": " << levelGetActiveUsersSlot << ",\n";
    os << "    \"actorIsAlive\": " << actorIsAliveSlot << ",\n";
    os << "    \"actorTryCreateAddActorPacket\": " << actorTryCreateAddActorPacketSlot << ",\n";
    os << "    \"blockSourceSetBlock\": " << blockSourceSetBlockSlot << ",\n";
    os << "    \"blockSourceSetExtraBlock\": " << blockSourceSetExtraBlockSlot << ",\n";
    os << "    \"actorSetArmor\": " << actorSetArmorSlot << ",\n";
    os << "    \"actorSetCarriedItem\": " << actorSetCarriedItemSlot << ",\n";
    os << "    \"actorSetOffhandSlot\": " << actorSetOffhandSlotSlot << ",\n";
    os << "    \"dimGetBlockSource\": " << dimGetBlockSourceSlot << ",\n";
    os << "    \"blockSourceSlotCount\": " << blockSourceSlotCount << ",\n";
    os << "    \"blockSourceGetBlockEntity\": " << blockSourceGetBlockEntitySlot << ",\n";
    os << "    \"blockSourceClipParams\": " << blockSourceClipParamsSlot << ",\n";
    os << "    \"blockSourceClip\": " << blockSourceClipSlot << ",\n";
    os << "    \"blockSourceGetDimensionId\": " << blockSourceGetDimensionIdSlot << ",\n";
    os << "    \"blockSourceGetLevel\": " << blockSourceGetLevelSlot << ",\n";
    os << "    \"blockSourceGetBlock\": " << blockSourceGetBlockSlot << ",\n";
    os << "    \"blockSourceGetExtraBlock\": " << blockSourceGetExtraBlockSlot << ",\n";
    os << "    \"levelGetLevelId\": " << levelGetLevelIdSlot << ",\n";
    os << "    \"levelGetBiomeRegistry\": " << levelGetBiomeRegistrySlot << ",\n";
    os << "    \"dimensionGetId\": " << dimensionGetIdSlot << ",\n";
    os << "    \"dimensionGetTimeOfDay\": " << dimensionGetTimeOfDaySlot << ",\n";
    os << "    \"theEndDimensionTick\": " << theEndDimensionTickSlot << ",\n";
    os << "    \"actorGetPosition\": " << actorGetPositionSlot << ",\n";
    os << "    \"actorGetInterpolatedRotation\": " << actorGetInterpolatedRotationSlot << ",\n";
    os << "    \"actorTeleportTo\": " << actorTeleportToSlot << ",\n";
    os << "    \"actorLerpMotion\": " << actorLerpMotionSlot << ",\n";
    os << "    \"lrpPreRenderUpdate\": " << lrpPreRenderUpdateSlot << ",\n";
    os << "    \"lrpTickRain\": " << lrpTickRainSlot << ",\n";
    os << "    \"lrcRender\": " << lrcRenderSlot << ",\n";
    os << "    \"optionsSetPlayerViewPerspective\": " << optionsSetPlayerViewPerspectiveSlot << ",\n";
    os << "    \"optionsGetPlayerViewPerspective\": " << optionsGetPlayerViewPerspectiveSlot << ",\n";
    os << "    \"optionsSetHideHud\": " << optionsSetHideHudSlot << ",\n";
    os << "    \"optionsGetHideHud\": " << optionsGetHideHudSlot << ",\n";
    os << "    \"loopbackSend\": " << loopbackSendSlot << ",\n";
    os << "    \"loopbackSendToServer\": " << loopbackSendToServerSlot << ",\n";
    os << "    \"loopbackSendToClient\": " << loopbackSendToClientSlot << ",\n";
    os << "    \"packetGetId\": " << packetGetIdSlot << ",\n";
    os << "    \"packetGetName\": " << packetGetNameSlot << ",\n";
    os << "    \"packetGetSerializationMode\": " << packetGetSerializationModeSlot << ",\n";
    os << "    \"packetSetSerializationMode\": " << packetSetSerializationModeSlot << ",\n";
    os << "    \"packetWriteWithMode\": " << packetWriteWithModeSlot << ",\n";
    os << "    \"packetWriteWithCtx\": " << packetWriteWithCtxSlot << ",\n";
    os << "    \"packetWrite\": " << packetWriteSlot << ",\n";
    os << "    \"packetReadWithCtx\": " << packetReadWithCtxSlot << ",\n";
    os << "    \"packetReadWithCtxImpl\": " << packetReadWithCtxImplSlot << ",\n";
    os << "    \"packetRead\": " << packetReadSlot << ",\n";
    os << "    \"packetReadImpl\": " << packetReadImplSlot << ",\n";
    os << "    \"dispatcherHandle\": " << dispatcherHandleSlot << ",\n";
    os << "    \"necMovePlayer\": " << necMovePlayerSlot << ",\n";
    os << "    \"necLevelChunk\": " << necLevelChunkSlot << ",\n";
    os << "    \"necSetTime\": " << necSetTimeSlot << ",\n";
    os << "    \"necStartGame\": " << necStartGameSlot << ",\n";
    os << "    \"necAddActor\": " << necAddActorSlot << ",\n";
    os << "    \"necAddPlayer\": " << necAddPlayerSlot << ",\n";
    os << "    \"mscTick\": " << mscTickSlot << ",\n";
    os << "    \"smscTick\": " << smscTickSlot << ",\n";
    os << "    \"scTick\": " << scTickSlot << ",\n";
    os << "    \"scHandleEvent\": " << scHandleEventSlot << ",\n";
    os << "    \"scBind4\": " << scBind4Slot << ",\n";
    os << "    \"msmLeaveScreen\": " << msmLeaveScreenSlot << ",\n";
    os << "    \"mgGetLevelListCache\": " << mgGetLevelListCacheSlot << ",\n";
    os << "    \"mgGetServerInstance\": " << mgGetServerInstanceSlot << ",\n";
    os << "    \"mgIsInServer\": " << mgIsInServerSlot << ",\n";
    os << "    \"llcDeleteLevel\": " << llcDeleteLevelSlot << ",\n";
    os << "    \"llcRefreshLevel\": " << llcRefreshLevelSlot << ",\n";
    os << "    \"llcHasLevelWithId\": " << llcHasLevelWithIdSlot << ",\n";
    os << "    \"llcGetBasePath\": " << llcGetBasePathSlot << ",\n";
    os << "    \"containerIsStillValid\": " << containerIsStillValidSlot << ",\n";
    os << "    \"uiSceneRender\": " << uiSceneRenderSlot << ",\n";
    os << "    \"ciSetThrottling\": " << ciSetThrottlingSlot << ",\n";
    os << "    \"ssfUpdateThunk\": " << ssfUpdateThunkSlot << ",\n";
    os << "    \"ssfUpdate\": " << ssfUpdateSlot << ",\n";
    os << "    \"ssfStreamPause\": " << ssfStreamPauseSlot << ",\n";
    os << "    \"ssfSetOutputDevice\": " << ssfSetOutputDeviceSlot << ",\n";
    os << "    \"ssfEnable\": " << ssfEnableSlot << ",\n";
    os << "    \"ssfLoadFromMemory\": " << ssfLoadFromMemorySlot << ",\n";
    os << "    \"mgGetResourcePackRepo\": " << mgGetResourcePackRepoSlot << ",\n";
    os << "    \"ciGetResourcePackRepo\": " << ciGetResourcePackRepoSlot << ",\n";
    os << "    \"rprRefreshPacks\": " << rprRefreshPacksSlot << ",\n";
    os << "    \"rprIsResourcePackLoaded\": " << rprIsResourcePackLoadedSlot << ",\n";
    os << "    \"rprAddWorldPackSource\": " << rprAddWorldPackSourceSlot << ",\n";
    os << "    \"rprAddWorldResourcePacks\": " << rprAddWorldResourcePacksSlot << ",\n";
    os << "    \"rprRemovePacksLoadedFromWorld\": " << rprRemovePacksLoadedFromWorldSlot << ",\n";
    os << "    \"mgSetRenderingSize\": " << mgSetRenderingSizeSlot << ",\n";
    os << "    \"mgSetUiSize\": " << mgSetUiSizeSlot << ",\n";
    os << "    \"ciGetViewportInfo\": " << ciGetViewportInfoSlot << ",\n";
    os << "    \"ciSetViewportInfo\": " << ciSetViewportInfoSlot << ",\n";
    os << "    \"bgfxGlSubmit\": " << bgfxGlSubmitSlot << ",\n";
    os << "    \"uiRenderContextFillRect\": " << uiRenderContextFillRectSlot << ",\n";
    os << "    \"clientGuiScaleSize\": " << clientGuiScaleSizeSlot << ",\n";
    os << "    \"levelGetMapSavedData\": " << levelGetMapSavedDataSlot << ",\n";
    os << "    \"actorGetRendererId\": " << actorGetRendererIdSlot << "\n";
    os << "  },\n";
    os << "  \"offsets\": {\n";
    os << "    \"dimBlockSourceOff\": " << formatSignedHex(dimBlockSourceOff) << ",\n";
    os << "    \"ciMinecraftOff\": " << formatSignedHex(ciMinecraftOff) << ",\n";
    os << "    \"ciMinecraftGameOff\": " << formatSignedHex(ciMinecraftGameOff) << ",\n";
    os << "    \"ciOptionsOff\": " << formatSignedHex(ciOptionsOff) << ",\n";
    os << "    \"ciLevelRendererOff\": " << formatSignedHex(ciLevelRendererOff) << ",\n";
    os << "    \"ciCameraEntityOff\": " << formatSignedHex(ciCameraEntityOff) << ",\n";
    os << "    \"mcSimTimerOff\": " << formatSignedHex(mcSimTimerOff) << ",\n";
    os << "    \"timerInlined\": " << (timerInlined ? "true" : "false") << ",\n";
    os << "    \"timerTimeScaleOff\": " << formatSignedHex(timerTimeScaleOff) << ",\n";
    os << "    \"timerTicksPerSecondOff\": " << formatSignedHex(timerTicksPerSecondOff) << ",\n";
    os << "    \"timerTicksOff\": " << formatSignedHex(timerTicksOff) << ",\n";
    os << "    \"timerAlphaOff\": " << formatSignedHex(timerAlphaOff) << ",\n";
    os << "    \"timerPassedTimeOff\": " << formatSignedHex(timerPassedTimeOff) << ",\n";
    os << "    \"actorStateVectorOff\": " << formatSignedHex(actorStateVectorOff) << ",\n";
    os << "    \"actorDimensionOff\": " << formatSignedHex(actorDimensionOff) << ",\n";
    os << "    \"dimensionIdOff\": " << formatSignedHex(dimensionIdOff) << ",\n";
    os << "    \"theEndDimensionDragonFightOff\": " << formatSignedHex(theEndDimensionDragonFightOff) << ",\n";
    os << "    \"levelTimeManagerOff\": " << formatSignedHex(levelTimeManagerOff) << ",\n";
    os << "    \"tickTimeManagerClockCtrlOff\": " << formatSignedHex(tickTimeManagerClockCtrlOff) << ",\n";
    os << "    \"tickTimeManagerClockRegistryOff\": " << formatSignedHex(tickTimeManagerClockRegistryOff) << ",\n";
    os << "    \"worldClockRegistryKeysOff\": " << formatSignedHex(worldClockRegistryKeysOff) << ",\n";
    os << "    \"worldClockRegistryValuesOff\": " << formatSignedHex(worldClockRegistryValuesOff) << ",\n";
    os << "    \"worldClockStoppedFlagOff\": " << formatSignedHex(worldClockStoppedFlagOff) << ",\n";
    os << "    \"dimensionWeatherOff\": " << formatSignedHex(dimensionWeatherOff) << ",\n";
    os << "    \"weatherRainTargetOff\": " << formatSignedHex(weatherRainTargetOff) << ",\n";
    os << "    \"weatherLightningTargetOff\": " << formatSignedHex(weatherLightningTargetOff) << ",\n";
    os << "    \"actorRotationOff\": " << formatSignedHex(actorRotationOff) << ",\n";
    os << "    \"levelRuntimeActorMgrOff\": " << formatSignedHex(levelRuntimeActorMgrOff) << ",\n";
    os << "    \"levelRuntimeActorListOff\": " << formatSignedHex(levelRuntimeActorListOff) << ",\n";
    os << "    \"levelGameplayUserMgrOff\": " << formatSignedHex(levelGameplayUserMgrOff) << ",\n";
    os << "    \"actorRemovedOff\": " << formatSignedHex(actorRemovedOff) << ",\n";
    os << "    \"lrLevelRendererPlayerOff\": " << formatSignedHex(lrLevelRendererPlayerOff) << ",\n";
    os << "    \"lrcCameraPosOff\": " << formatSignedHex(lrcCameraPosOff) << ",\n";
    os << "    \"lrcCameraTargetPosOff\": " << formatSignedHex(lrcCameraTargetPosOff) << ",\n";
    os << "    \"lrpCameraPosOff\": " << formatSignedHex(lrpCameraPosOff) << ",\n";
    os << "    \"lrpCameraTargetPosOff\": " << formatSignedHex(lrpCameraTargetPosOff) << ",\n";
    os << "    \"lrpNegCameraTargetPosOff\": " << formatSignedHex(lrpNegCameraTargetPosOff) << ",\n";
    os << "    \"lrpViewMatrixOff\": " << formatSignedHex(lrpViewMatrixOff) << ",\n";
    os << "    \"lrpCameraForwardOff\": " << formatSignedHex(lrpCameraForwardOff) << ",\n";
    os << "    \"lrpCameraUpOff\": " << formatSignedHex(lrpCameraUpOff) << ",\n";
    os << "    \"lrpCameraUnderLiquidOff\": " << formatSignedHex(lrpCameraUnderLiquidOff) << ",\n";
    os << "    \"blockSourceDimensionOff\": " << formatSignedHex(blockSourceDimensionOff) << ",\n";
    os << "    \"blockSourceLevelOff\": " << formatSignedHex(blockSourceLevelOff) << ",\n";
    os << "    \"levelIdOff\": " << formatSignedHex(levelIdOff) << ",\n";
    os << "    \"biomeRegistryVecOff\": " << formatSignedHex(biomeRegistryVecOff) << ",\n";
    os << "    \"biomeRainOff\": " << formatSignedHex(biomeRainOff) << ",\n";
    os << "    \"mscScreenModelOff\": " << formatSignedHex(mscScreenModelOff) << ",\n";
    os << "    \"mgGameServerStartupOff\": " << formatSignedHex(mgGameServerStartupOff) << ",\n";
    os << "    \"mgLevelListCacheOff\": " << formatSignedHex(mgLevelListCacheOff) << ",\n";
    os << "    \"mgServerInstanceOff\": " << formatSignedHex(mgServerInstanceOff) << ",\n";
    os << "    \"packetHandlerOff\": " << formatSignedHex(packetHandlerOff) << ",\n";
    os << "    \"hscIsCreativeOff\": " << formatSignedHex(hscIsCreativeOff) << ",\n";
    os << "    \"hscIsSpectatorOff\": " << formatSignedHex(hscIsSpectatorOff) << ",\n";
    os << "    \"screenViewCurrentTimeOff\": " << formatSignedHex(screenViewCurrentTimeOff) << ",\n";
    os << "    \"particleEngineInitializedOff\": " << formatSignedHex(particleEngineInitializedOff) << ",\n";
    os << "    \"particleEngineLastTickTimeOff\": " << formatSignedHex(particleEngineLastTickTimeOff) << ",\n";
    os << "    \"mgGameRendererOff\": " << formatSignedHex(mgGameRendererOff) << ",\n";
    os << "    \"gameRendererLowFreqUIRenderOff\": " << formatSignedHex(gameRendererLowFreqUIRenderOff) << ",\n";
    os << "    \"ciThrottlingEnabledOff\": " << formatSignedHex(ciThrottlingEnabledOff) << ",\n";
    os << "    \"ciThrottlingTickFreqOff\": " << formatSignedHex(ciThrottlingTickFreqOff) << ",\n";
    os << "    \"ciThrottlingRenderFreqOff\": " << formatSignedHex(ciThrottlingRenderFreqOff) << ",\n";
    os << "    \"lrParticleEngineOff\": " << formatSignedHex(lrParticleEngineOff) << ",\n";
    os << "    \"lrParticleSystemEngineOff\": " << formatSignedHex(lrParticleSystemEngineOff) << ",\n";
    os << "    \"ssfFmodSystemOff\": " << formatSignedHex(ssfFmodSystemOff) << ",\n";
    os << "    \"ssfEnabledOff\": " << formatSignedHex(ssfEnabledOff) << ",\n";
    os << "    \"actorSpatialNetworkDataOff\": " << formatSignedHex(actorSpatialNetworkDataOff) << ",\n";
    os << "    \"actorCategoriesOff\": " << formatSignedHex(actorCategoriesOff) << ",\n";
    os << "    \"actorRendererIdOff\": " << formatSignedHex(actorRendererIdOff) << ",\n";
#define PLAYBACK_JSON_ANIMATION_OFFSET(field) os << "    \"" #field "\": " << field << ",\n";
    PLAYBACK_ANIMATION_OFFSETS(PLAYBACK_JSON_ANIMATION_OFFSET)
#undef PLAYBACK_JSON_ANIMATION_OFFSET
#undef PLAYBACK_ANIMATION_OFFSETS
    os << "    \"subChunkStride\": " << formatSignedHex(subChunkStride) << ",\n";
#define PLAYBACK_JSON_OFFSET(field) os << "    \"" #field "\": " << formatSignedHex(field) << ",\n";
    PLAYBACK_WORLD_OFFSETS(PLAYBACK_JSON_OFFSET)
#undef PLAYBACK_JSON_OFFSET
    os << "    \"dimensionWaitComponentStride\": " << formatSignedHex(dimensionWaitComponentStride) << ",\n";
    os << "    \"userEntityIdComponentStride\": " << formatSignedHex(userEntityIdComponentStride) << ",\n";
    os << "    \"userEntityIdUuidOff\": " << formatSignedHex(userEntityIdUuidOff) << ",\n";
    os << "    \"mgResourcePackRepoOff\": " << formatSignedHex(mgResourcePackRepoOff) << ",\n";
    os << "    \"rprCurrentWorldPathOff\": " << formatSignedHex(rprCurrentWorldPathOff) << ",\n";
    os << "    \"bgfxRenderFrameResolutionOff\": " << formatSignedHex(bgfxRenderFrameResolutionOff) << ",\n";
    os << "    \"bgfxRenderFrameWidthOff\": " << formatSignedHex(bgfxRenderFrameWidthOff) << ",\n";
    os << "    \"ciViewportInfoOff\": " << formatSignedHex(ciViewportInfoOff) << ",\n";
    os << "    \"bgfxRenderFrameFlagsOff\": " << formatSignedHex(bgfxRenderFrameFlagsOff) << ",\n";
    os << "    \"bgfxGlBackBufferFboOff\": " << formatSignedHex(bgfxGlBackBufferFboOff) << ",\n";
    os << "    \"bgfxGlMsaaBackBufferFboOff\": " << formatSignedHex(bgfxGlMsaaBackBufferFboOff) << ",\n";
    os << "    \"bgfxRenderFrameHeightOff\": " << formatSignedHex(bgfxRenderFrameHeightOff) << ",\n";
    os << "    \"mobEffectDurationOff\": " << formatSignedHex(mobEffectDurationOff) << ",\n";
    os << "    \"playerItemInUseOff\": " << formatSignedHex(playerItemInUseOff) << ",\n";
    os << "    \"screenMetricsOff\": " << formatSignedHex(screenMetricsOff) << ",\n";
    os << "    \"screenMetricsSizeOff\": " << formatSignedHex(screenMetricsSizeOff) << ",\n";
    os << "    \"mapItemSavedDataColorsOff\": " << formatSignedHex(mapItemSavedDataColorsOff) << ",\n";
    os << "    \"sceneClearPassNameArgIndex\": " << sceneClearPassNameArgIndex << "\n";
    os << "  },\n";
    os << "  \"rvas\": {\n";
    os << "    \"ciGetCurrentSceneStack\": " << formatRvaHex(ciGetCurrentSceneStackVa, loadBias) << ",\n";
    os << "    \"sceneStackSchedulePop\": " << formatRvaHex(sceneStackSchedulePopVa, loadBias) << ",\n";
    os << "    \"sceneStackGetScheduledPopCount\": " << formatRvaHex(sceneStackGetScheduledPopCountVa, loadBias)
       << ",\n";
    os << "    \"sceneStackIsOnSceneStack\": " << formatRvaHex(sceneStackIsOnSceneStackVa, loadBias) << ",\n";
    os << "    \"levelFetchEntity\": " << formatRvaHex(levelFetchEntityVa, loadBias) << ",\n";
    os << "    \"levelSetSimPaused\": " << formatRvaHex(levelSetSimPausedVa, loadBias) << ",\n";
    os << "    \"levelGetRuntimeEntity\": " << formatRvaHex(levelGetRuntimeEntityVa, loadBias) << ",\n";
    os << "    \"levelGetRuntimeEntityImpl\": " << formatRvaHex(levelGetRuntimeEntityImplVa, loadBias) << ",\n";
    os << "    \"levelGetRuntimeActorList\": " << formatRvaHex(levelGetRuntimeActorListVa, loadBias) << ",\n";
    os << "    \"levelForEachPlayer\": " << formatRvaHex(levelForEachPlayerVa, loadBias) << ",\n";
    os << "    \"levelForEachPlayerConst\": " << formatRvaHex(levelForEachPlayerConstVa, loadBias) << ",\n";
    os << "    \"levelGetActiveUsers\": " << formatRvaHex(levelGetActiveUsersVa, loadBias) << ",\n";
    os << "    \"actorIsAlive\": " << formatRvaHex(actorIsAliveVa, loadBias) << ",\n";
    os << "    \"actorTryCreateAddActorPacket\": " << formatRvaHex(actorTryCreateAddActorPacketVa, loadBias) << ",\n";
    os << "    \"movementInterpolatorStop\": " << formatRvaHex(movementInterpolatorStopVa, loadBias) << ",\n";
    os << "    \"blockSourceSetBlock\": " << formatRvaHex(blockSourceSetBlockVa, loadBias) << ",\n";
    os << "    \"blockSourceSetExtraBlock\": " << formatRvaHex(blockSourceSetExtraBlockVa, loadBias) << ",\n";
    os << "    \"compoundTagDeletingDtor\": " << formatRvaHex(compoundTagDeletingDtorVa, loadBias) << ",\n";
    os << "    \"nbtIoRead\": " << formatRvaHex(nbtIoReadVa, loadBias) << ",\n";
    os << "    \"tryGetBlockFromNbt\": " << formatRvaHex(tryGetBlockFromNbtVa, loadBias) << ",\n";
    os << "    \"itemStackDtor\": " << formatRvaHex(itemStackDtorVa, loadBias) << ",\n";
    os << "    \"itemStackBaseLoad\": " << formatRvaHex(itemStackBaseLoadVa, loadBias) << ",\n";
    os << "    \"itemStackFromTag\": " << formatRvaHex(itemStackFromTagVa, loadBias) << ",\n";
    os << "    \"actorSetArmor\": " << formatRvaHex(actorSetArmorVa, loadBias) << ",\n";
    os << "    \"actorSetCarriedItem\": " << formatRvaHex(actorSetCarriedItemVa, loadBias) << ",\n";
    os << "    \"actorSetOffhandSlot\": " << formatRvaHex(actorSetOffhandSlotVa, loadBias) << ",\n";
    os << "    \"actorGetDimensionBlockSource\": " << formatRvaHex(actorGetDimensionBlockSourceVa, loadBias) << ",\n";
    os << "    \"dimGetBlockSource\": " << formatRvaHex(dimGetBlockSourceVa, loadBias) << ",\n";
    os << "    \"blockSourceGetBlockEntity\": " << formatRvaHex(blockSourceGetBlockEntityVa, loadBias) << ",\n";
    os << "    \"blockSourceClip\": " << formatRvaHex(blockSourceClipVa, loadBias) << ",\n";
    os << "    \"blockSourceGetDimensionId\": " << formatRvaHex(blockSourceGetDimensionIdVa, loadBias) << ",\n";
    os << "    \"blockSourceGetLevel\": " << formatRvaHex(blockSourceGetLevelVa, loadBias) << ",\n";
    os << "    \"blockSourceGetBlock\": " << formatRvaHex(blockSourceGetBlockVa, loadBias) << ",\n";
    os << "    \"blockSourceGetExtraBlock\": " << formatRvaHex(blockSourceGetExtraBlockVa, loadBias) << ",\n";
    os << "    \"levelGetLevelId\": " << formatRvaHex(levelGetLevelIdVa, loadBias) << ",\n";
    os << "    \"blockSourceGetBiome\": " << formatRvaHex(blockSourceGetBiomeVa, loadBias) << ",\n";
    os << "    \"biomeGetTemperature\": " << formatRvaHex(biomeGetTemperatureVa, loadBias) << ",\n";
    os << "    \"biomeRegistryLookupById\": " << formatRvaHex(biomeRegistryLookupByIdVa, loadBias) << ",\n";
    os << "    \"hitResultWeakRefRelease\": " << formatRvaHex(hitResultWeakRefReleaseVa, loadBias) << ",\n";
    os << "    \"serverLevelSubTick\": " << formatRvaHex(serverLevelSubTickVa, loadBias) << ",\n";
    os << "    \"loopbackSendToClient\": " << formatRvaHex(loopbackSendToClientVa, loadBias) << ",\n";
    os << "    \"mcPacketsCreatePacket\": " << formatRvaHex(mcPacketsCreatePacketVa, loadBias) << ",\n";
    os << "    \"mscTick\": " << formatRvaHex(mscTickVa, loadBias) << ",\n";
    os << "    \"smscTick\": " << formatRvaHex(smscTickVa, loadBias) << ",\n";
    os << "    \"msmStartLocalServerAsync\": " << formatRvaHex(msmStartLocalServerAsyncVa, loadBias) << ",\n";
    os << "    \"levelSettingsDefaultCtor\": " << formatRvaHex(levelSettingsDefaultCtorVa, loadBias) << ",\n";
    os << "    \"levelSettingsFromLevelDataCtor\": " << formatRvaHex(levelSettingsFromLevelDataCtorVa, loadBias)
       << ",\n";
    os << "    \"levelSettingsDtor\": " << formatRvaHex(levelSettingsDtorVa, loadBias) << ",\n";
    os << "    \"igssCanStartLocalServer\": " << formatRvaHex(igssCanStartLocalServerVa, loadBias) << ",\n";
    os << "    \"igssStartLocalServerAsync\": " << formatRvaHex(igssStartLocalServerAsyncVa, loadBias) << ",\n";
    os << "    \"igssIsInServer\": " << formatRvaHex(igssIsInServerVa, loadBias) << ",\n";
    os << "    \"mgGetLevelListCache\": " << formatRvaHex(mgGetLevelListCacheVa, loadBias) << ",\n";
    os << "    \"mgGetServerInstance\": " << formatRvaHex(mgGetServerInstanceVa, loadBias) << ",\n";
    os << "    \"mgIsInServer\": " << formatRvaHex(mgIsInServerVa, loadBias) << ",\n";
    os << "    \"optionsGetHideHud\": " << formatRvaHex(optionsGetHideHudVa, loadBias) << ",\n";
    os << "    \"hudTouchControlsVisible\": " << formatRvaHex(hudTouchControlsVisibleVa, loadBias) << ",\n";
    os << "    \"optionsSetHideHud\": " << formatRvaHex(optionsSetHideHudVa, loadBias) << ",\n";
    os << "    \"lpLocalPlayerTurn\": " << formatRvaHex(lpLocalPlayerTurnVa, loadBias) << ",\n";
    os << "    \"lpApplyTurnDelta\": " << formatRvaHex(lpApplyTurnDeltaVa, loadBias) << ",\n";
    os << "    \"dimensionTypeGetter\": " << formatRvaHex(dimensionTypeGetterVa, loadBias) << ",\n";
    os << "    \"clientLevelGetDimension\": " << formatRvaHex(clientLevelGetDimensionVa, loadBias) << ",\n";
    os << "    \"serverLevelGetOrCreateDimension\": " << formatRvaHex(serverLevelGetOrCreateDimensionVa, loadBias)
       << ",\n";
    os << "    \"serverLevelGetPlayerByUuid\": " << formatRvaHex(serverLevelGetPlayerByUuidVa, loadBias) << ",\n";
    os << "    \"serverPlayerChangeDimension\": " << formatRvaHex(serverPlayerChangeDimensionVa, loadBias) << ",\n";
    os << "    \"levelRequestPlayerChangeDimension\": " << formatRvaHex(levelRequestPlayerChangeDimensionVa, loadBias)
       << ",\n";
    os << "    \"mcUpdateGraphics\": " << formatRvaHex(mcUpdateGraphicsVa, loadBias) << ",\n";
    os << "    \"scopedItemRegistryCtor\": " << formatRvaHex(scopedItemRegistryCtorVa, loadBias) << ",\n";
    os << "    \"scopedItemRegistryDtor\": " << formatRvaHex(scopedItemRegistryDtorVa, loadBias) << ",\n";
    os << "    \"itemRegistryGet\": " << formatRvaHex(itemRegistryGetVa, loadBias) << ",\n";
    os << "    \"weakPtrReleaseWeak\": " << formatRvaHex(weakPtrReleaseWeakVa, loadBias) << ",\n";
    os << "    \"mcOuterUpdate\": " << formatRvaHex(mcOuterUpdateVa, loadBias) << ",\n";
    os << "    \"timerAdvanceTime\": " << formatRvaHex(timerAdvanceTimeVa, loadBias) << ",\n";
    os << "    \"particleEngineTick\": " << formatRvaHex(particleEngineTickVa, loadBias) << ",\n";
    os << "    \"particleEngineRender\": " << formatRvaHex(particleEngineRenderVa, loadBias) << ",\n";
    os << "    \"particleSystemEngineRender\": " << formatRvaHex(particleSystemEngineRenderVa, loadBias) << ",\n";
    os << "    \"particleEngineRenderCustomParticles\": "
       << formatRvaHex(particleEngineRenderCustomParticlesVa, loadBias) << ",\n";
    os << "    \"subChunkStateGet\": " << formatRvaHex(subChunkStateGetVa, loadBias) << ",\n";
    os << "    \"subChunkStateSet\": " << formatRvaHex(subChunkStateSetVa, loadBias) << ",\n";
    os << "    \"clientInstanceOnTick\": " << formatRvaHex(clientInstanceOnTickVa, loadBias) << ",\n";
    os << "    \"itemInHandRendererTick\": " << formatRvaHex(itemInHandRendererTickVa, loadBias) << ",\n";
    os << "    \"scHandleEvent\": " << formatRvaHex(scHandleEventVa, loadBias) << ",\n";
    os << "    \"scBind4\": " << formatRvaHex(scBind4Va, loadBias) << ",\n";
    os << "    \"hscTick\": " << formatRvaHex(hscTickVa, loadBias) << ",\n";
    os << "    \"hscShowSurvivalUi\": " << formatRvaHex(hscShowSurvivalUiVa, loadBias) << ",\n";
    os << "    \"actorIsSpectator\": " << formatRvaHex(actorIsSpectatorVa, loadBias) << ",\n";
    os << "    \"uiPropertyBagSetBool\": " << formatRvaHex(uiPropertyBagSetBoolVa, loadBias) << ",\n";
    os << "    \"uiPropertyBagSetString\": " << formatRvaHex(uiPropertyBagSetStringVa, loadBias) << ",\n";
    os << "    \"msmLeaveScreen\": " << formatRvaHex(msmLeaveScreenVa, loadBias) << ",\n";
    os << "    \"theEndDimensionTick\": " << formatRvaHex(theEndDimensionTickVa, loadBias) << ",\n";
    os << "    \"worldClockSetStopped\": " << formatRvaHex(worldClockSetStoppedVa, loadBias) << ",\n";
    os << "    \"dimensionGetTimeOfDay\": " << formatRvaHex(dimensionGetTimeOfDayVa, loadBias) << ",\n";
    os << "    \"lrpTickRain\": " << formatRvaHex(lrpTickRainVa, loadBias) << ",\n";
    os << "    \"ardExtractRenderTextObjects\": " << formatRvaHex(ardExtractRenderTextObjectsVa, loadBias) << ",\n";
    os << "    \"steadyClockNowPlt\": " << formatRvaHex(steadyClockNowPltVa, loadBias) << ",\n";
    os << "    \"screenViewRender\": " << formatRvaHex(screenViewRenderVa, loadBias) << ",\n";
    os << "    \"gameRendererRenderCurrentFrame\": " << formatRvaHex(gameRendererRenderCurrentFrameVa, loadBias)
       << ",\n";
    os << "    \"gameRendererSetLowFreqUIRender\": " << formatRvaHex(gameRendererSetLowFreqUIRenderVa, loadBias)
       << ",\n";
    os << "    \"ciSetThrottling\": " << formatRvaHex(ciSetThrottlingVa, loadBias) << ",\n";
    os << "    \"sceneClearPassCreate\": " << formatRvaHex(sceneClearPassCreateVa, loadBias) << ",\n";
    os << "    \"sceneClearPassExecute\": " << formatRvaHex(sceneClearPassExecuteVa, loadBias) << ",\n";
    os << "    \"bgfxSetViewClear\": " << formatRvaHex(bgfxSetViewClearVa, loadBias) << ",\n";
    os << "    \"lrcRenderSky\": " << formatRvaHex(lrcRenderSkyVa, loadBias) << ",\n";
    os << "    \"lrcRenderClouds\": " << formatRvaHex(lrcRenderCloudsVa, loadBias) << ",\n";
    os << "    \"particleEngineClear\": " << formatRvaHex(particleEngineClearVa, loadBias) << ",\n";
    os << "    \"particleSystemEngineClear\": " << formatRvaHex(particleSystemEngineClearVa, loadBias) << ",\n";
    os << "    \"renderChunkClearMeshData\": " << formatRvaHex(renderChunkClearMeshDataVa, loadBias) << ",\n";
    os << "    \"renderChunkGeometryReset\": " << formatRvaHex(renderChunkGeometryResetVa, loadBias) << ",\n";
    os << "    \"renderChunkEndRebuild\": " << formatRvaHex(renderChunkEndRebuildVa, loadBias) << ",\n";
    os << "    \"ssfUpdateThunk\": " << formatRvaHex(ssfUpdateThunkVa, loadBias) << ",\n";
    os << "    \"ssfUpdate\": " << formatRvaHex(ssfUpdateVa, loadBias) << ",\n";
    os << "    \"ssfStreamPause\": " << formatRvaHex(ssfStreamPauseVa, loadBias) << ",\n";
    os << "    \"ssfSetOutputDevice\": " << formatRvaHex(ssfSetOutputDeviceVa, loadBias) << ",\n";
    os << "    \"ssfEnable\": " << formatRvaHex(ssfEnableVa, loadBias) << ",\n";
    os << "    \"ssfLoadFromMemory\": " << formatRvaHex(ssfLoadFromMemoryVa, loadBias) << ",\n";
    os << "    \"actorRenderDispatcherRender6\": " << formatRvaHex(actorRenderDispatcherRender6Va, loadBias) << ",\n";
    os << "    \"actorRenderDispatcherRender5\": " << formatRvaHex(actorRenderDispatcherRender5Va, loadBias) << ",\n";
    os << "    \"actorRenderDispatcherRender3\": " << formatRvaHex(actorRenderDispatcherRender3Va, loadBias) << ",\n";
    os << "    \"actorRenderDispatcherGetRenderer\": " << formatRvaHex(actorRenderDispatcherGetRendererVa, loadBias) << ",\n";
    os << "    \"actorSetActorRendererId\": " << formatRvaHex(actorSetActorRendererIdVa, loadBias) << ",\n";
    os << "    \"hashedStringMoveAssign\": " << formatRvaHex(hashedStringMoveAssignVa, loadBias) << ",\n";
    os << "    \"hashedStringCopyAssign\": " << formatRvaHex(hashedStringCopyAssignVa, loadBias) << ",\n";
    os << "    \"fullScreenEffectRendererRender\": " << formatRvaHex(fullScreenEffectRendererRenderVa, loadBias) << ",\n";
    os << "    \"playerIsScoping\": " << formatRvaHex(playerIsScopingVa, loadBias) << ",\n";
    os << "    \"actorSetPos\": " << formatRvaHex(actorSetPosVa, loadBias) << ",\n";
    os << "    \"actorSetPosImpl\": " << formatRvaHex(actorSetPosImplVa, loadBias) << ",\n";
    os << "    \"actorSetRot\": " << formatRvaHex(actorSetRotVa, loadBias) << ",\n";
    os << "    \"lrpGetFov\": " << formatRvaHex(lrpGetFovVa, loadBias) << ",\n";
    os << "    \"actorGetEffect\": " << formatRvaHex(actorGetEffectVa, loadBias) << ",\n";
    os << "    \"actorHasEffect\": " << formatRvaHex(actorHasEffectVa, loadBias) << ",\n";
    os << "    \"hudVignetteRendererRender\": " << formatRvaHex(hudVignetteRendererRenderVa, loadBias) << ",\n";
    os << "    \"mapItemGetMapId\": " << formatRvaHex(mapItemGetMapIdVa, loadBias) << ",\n";
    os << "    \"mapItemSavedDataGetFullDataPacket\": "
       << formatRvaHex(mapItemSavedDataGetFullDataPacketVa, loadBias) << ",\n";
    os << "    \"onScreenEffectRender\": " << formatRvaHex(onScreenEffectRenderVa, loadBias) << ",\n";
    os << "    \"itemInHandRendererOverlayRender\": " << formatRvaHex(itemInHandRendererOverlayRenderVa, loadBias) << ",\n";
    os << "    \"vanillaOffsetGetCameraPos\": " << formatRvaHex(vanillaOffsetGetCameraPosVa, loadBias) << ",\n";
    os << "    \"actorIsOnFire\": " << formatRvaHex(actorIsOnFireVa, loadBias) << ",\n";
    os << "    \"vanillaCameraApiTryGetPortalData\": " << formatRvaHex(vanillaCameraApiTryGetPortalDataVa, loadBias)
       << ",\n";
    os << "    \"togglePerspective\": " << formatRvaHex(togglePerspectiveVa, loadBias) << ",\n";
    os << "    \"entityGetStatusFlag\": " << formatRvaHex(entityGetStatusFlagVa, loadBias) << ",\n";
    os << "    \"entitySetStatusFlag\": " << formatRvaHex(entitySetStatusFlagVa, loadBias) << ",\n";
    os << "    \"onGroundSetFlag\": " << formatRvaHex(onGroundSetFlagVa, loadBias) << ",\n";
    os << "    \"fallFlyTicksAssure\": " << formatRvaHex(fallFlyTicksAssureVa, loadBias) << ",\n";
    os << "    \"fallFlyTicksEmplaceRaw\": " << formatRvaHex(fallFlyTicksEmplaceRawVa, loadBias) << ",\n";
    os << "    \"itemInUseTicksDuringMovementAssure\": " << formatRvaHex(itemInUseTicksDuringMovementAssureVa, loadBias)
       << ",\n";
    os << "    \"itemInUseAssure\": " << formatRvaHex(itemInUseAssureVa, loadBias) << ",\n";
    os << "    \"itemInUseEmplaceRaw\": " << formatRvaHex(itemInUseEmplaceRawVa, loadBias) << ",\n";
    os << "    \"levelRendererPlayerBobView\": " << formatRvaHex(levelRendererPlayerBobViewVa, loadBias) << ",\n";
    os << "    \"levelRendererPlayerGetFovWithoutGameplay\": "
       << formatRvaHex(levelRendererPlayerGetFovWithoutGameplayVa, loadBias) << ",\n";
    os << "    \"actorGetSpatialNetworkData\": " << formatRvaHex(actorGetSpatialNetworkDataVa, loadBias) << ",\n";
    os << "    \"subChunkResetLights\": " << formatRvaHex(subChunkResetLightsVa, loadBias) << ",\n";
    os << "    \"subChunkReset\": " << formatRvaHex(subChunkResetVa, loadBias) << ",\n";
    os << "    \"subChunkSetBlocksToUniform\": " << formatRvaHex(subChunkSetBlocksToUniformVa, loadBias) << ",\n";
    os << "    \"levelChunkDeserializeSubChunk\": " << formatRvaHex(levelChunkDeserializeSubChunkVa, loadBias) << ",\n";
    os << "    \"levelChunkDeserializeBiomes\": " << formatRvaHex(levelChunkDeserializeBiomesVa, loadBias) << ",\n";
    os << "    \"levelChunkDeserializeBorderBlocks\": " << formatRvaHex(levelChunkDeserializeBorderBlocksVa, loadBias)
       << ",\n";
    os << "    \"levelChunkGetSubChunk\": " << formatRvaHex(levelChunkGetSubChunkVa, loadBias) << ",\n";
    auto emitRva = [&](std::string_view name, uintptr_t va) {
        name.remove_suffix(std::string_view("Va").size());
        os << "    \"" << name << "\": " << formatRvaHex(va, loadBias) << ",\n";
    };
#define PLAYBACK_JSON_RVA(field) emitRva(#field, field);
    PLAYBACK_WORLD_VAS(PLAYBACK_JSON_RVA)
#undef PLAYBACK_JSON_RVA
    os << "    \"mgGetResourcePackRepo\": " << formatRvaHex(mgGetResourcePackRepoVa, loadBias) << ",\n";
    os << "    \"ciGetResourcePackRepo\": " << formatRvaHex(ciGetResourcePackRepoVa, loadBias) << ",\n";
    os << "    \"rprRefreshPacks\": " << formatRvaHex(rprRefreshPacksVa, loadBias) << ",\n";
    os << "    \"rprIsResourcePackLoaded\": " << formatRvaHex(rprIsResourcePackLoadedVa, loadBias) << ",\n";
    os << "    \"rprAddWorldPackSource\": " << formatRvaHex(rprAddWorldPackSourceVa, loadBias) << ",\n";
    os << "    \"rprAddWorldResourcePacks\": " << formatRvaHex(rprAddWorldResourcePacksVa, loadBias) << ",\n";
    os << "    \"rprRemovePacksLoadedFromWorld\": " << formatRvaHex(rprRemovePacksLoadedFromWorldVa, loadBias) << ",\n";
    os << "    \"bgfxGlSubmit\": " << formatRvaHex(bgfxGlSubmitVa, loadBias) << ",\n";
    os << "    \"mgSetRenderingSize\": " << formatRvaHex(mgSetRenderingSizeVa, loadBias) << ",\n";
    os << "    \"mgSetUiSize\": " << formatRvaHex(mgSetUiSizeVa, loadBias) << ",\n";
    os << "    \"ciGetViewportInfo\": " << formatRvaHex(ciGetViewportInfoVa, loadBias) << ",\n";
    os << "    \"ciSetViewportInfo\": " << formatRvaHex(ciSetViewportInfoVa, loadBias) << ",\n";
    os << "    \"bgfxGlUpdateResolution\": " << formatRvaHex(bgfxGlUpdateResolutionVa, loadBias) << ",\n";
    os << "    \"bgfxGlContextResize\": " << formatRvaHex(bgfxGlContextResizeVa, loadBias) << ",\n";
    os << "    \"containerIsStillValid\": [";
    for (size_t i = 0; i < containerIsStillValidVas.size(); ++i) {
        if (i > 0) os << ", ";
        os << formatRvaHex(containerIsStillValidVas[i], loadBias);
    }
    os << "]\n";
    os << "  },\n";
    os << "  \"errors\": [";
    for (size_t i = 0; i < errors.size(); ++i) {
        if (i > 0) os << ", ";
        os << "\"" << jsonEscape(errors[i]) << "\"";
    }
    os << "]\n";
    os << "}";
    return os.str();
}

std::string AndroidGameAnchors::summaryString() const {
    char buf[1280];
    std::snprintf(
        buf,
        sizeof(buf),
        "mcpe=%s line=%s build=%s ms=%.1f coreCam=%d pkt=%d world=%d actorEnumeration=%d errs=%zu "
        "[CI=%d Lv=%d LP=%d Opt=%s] [tick=%d glr=%d lrcPos=0x%x simTimer=0x%x(inl=%d) nec(mp=%d,lcp=%d)] "
        "[mscOff=0x%x igssOff=0x%x mg(llc=%d,si=%d,iis=%d) llc(del=%d,has=%d,bp=%d) pkt(w=%d,r=%d/%d,h=0x%x)] "
        "hasLevelSimPauseHooks=%d levelSetSimPausedSlot=%d levelSetSimPausedVa=0x%llx "
        "phase1PacketLayouts=%d phase2PacketLayouts=%d levelSettingsLaunchLayout=%d "
        "levelSettingsSeedOff=%d levelSettingsGameTypeOff=%d levelSettingsForceGameTypeOff=%d "
        "levelSettingsGeneratorOff=%d levelSettingsImmutableWorldOff=%d levelSettingsMultiplayerIntentOff=%d "
        "levelSettingsLanBroadcastIntentOff=%d levelSettingsDaylightCycleOff=%d "
        "levelSettingsDisablePlayerInteractionsOff=%d levelSettingsDefaultSpawnOff=%d",
        mcpeFound ? "1" : "0",
        majorLine.c_str(),
        buildIdHex.empty() ? "none" : buildIdHex.substr(0, std::min<size_t>(12u, buildIdHex.size())).c_str(),
        resolveMs,
        hasCoreCameraHooks() ? 1 : 0,
        hasPacketHooks() ? 1 : 0,
        hasWorldLaunchHooks() ? 1 : 0,
        hasActorEnumerationAnchors() ? 1 : 0,
        errors.size(),
        ciSlotCount,
        levelSlotCount,
        lpSlotCount,
        optionsRttiClass.c_str(),
        levelTickSlot,
        ciGetLevelRendererSlot,
        static_cast<unsigned int>(std::max(0, lrcCameraPosOff)),
        static_cast<unsigned int>(std::max(0, mcSimTimerOff)),
        timerInlined ? 1 : 0,
        necMovePlayerSlot,
        necLevelChunkSlot,
        static_cast<unsigned int>(std::max(0, mscScreenModelOff)),
        static_cast<unsigned int>(std::max(0, mgGameServerStartupOff)),
        mgGetLevelListCacheSlot,
        mgGetServerInstanceSlot,
        mgIsInServerSlot,
        llcDeleteLevelSlot,
        llcHasLevelWithIdSlot,
        llcGetBasePathSlot,
        packetWriteSlot,
        packetReadSlot,
        packetReadImplSlot,
        static_cast<unsigned int>(std::max(0, packetHandlerOff)),
        hasLevelSimPauseHooks() ? 1 : 0,
        levelSetSimPausedSlot,
        static_cast<unsigned long long>(levelSetSimPausedVa),
        hasPhase1PacketLayouts() ? 1 : 0,
        hasPhase2PacketLayouts() ? 1 : 0,
        packets.hasLevelSettingsLaunchLayout() ? 1 : 0,
        packets.levelSettingsSeedOff,
        packets.levelSettingsGameTypeOff,
        packets.levelSettingsForceGameTypeOff,
        packets.levelSettingsGeneratorOff,
        packets.levelSettingsImmutableWorldOff,
        packets.levelSettingsMultiplayerIntentOff,
        packets.levelSettingsLanBroadcastIntentOff,
        packets.levelSettingsDaylightCycleOff,
        packets.levelSettingsDisablePlayerInteractionsOff,
        packets.levelSettingsDefaultSpawnOff
    );
    std::ostringstream os;
    os << buf;
    os << " mobEquipmentRuntimeIdOff=" << packets.mobEquipmentRuntimeIdOff;
    os << " mobEquipmentSelectedSlotOff=" << packets.mobEquipmentSelectedSlotOff;
    os << " mobEquipmentContainerIdOff=" << packets.mobEquipmentContainerIdOff;
    os << " lcnhPendingChunksSizeOff=" << lcnhPendingChunksSizeOff;
    os << " lcnhDeferredCallbacksSizeOff=" << lcnhDeferredCallbacksSizeOff;
#define PLAYBACK_TEXT_READY(method) os << " " #method "=" << (method() ? 1 : 0);
#define PLAYBACK_TEXT_INT(field)    os << " " #field "=" << field;
#define PLAYBACK_TEXT_VA(field)     os << " " #field "=0x" << std::hex << field << std::dec;
    PLAYBACK_WORLD_READINESS(PLAYBACK_TEXT_READY)
    PLAYBACK_TEXT_INT(sceneStackIsOnSceneStackSlot)
    PLAYBACK_TEXT_VA(sceneStackIsOnSceneStackVa)
    os << " levelChunkStateLoadedVal=" << static_cast<unsigned>(levelChunkStateLoadedVal);
    os << " appFocusStateFocusedVal=" << appFocusStateFocusedVal;
    os << " optionIdEcoMode=" << optionIdEcoMode;
    os << " levelChunkSerializeBiomesIsClosure=" << (levelChunkSerializeBiomesIsClosure ? 1 : 0);
    os << " playerStartUsingItemHasSource=" << (playerStartUsingItemHasSource ? 1 : 0);
    os << " itemInUseTypeHash=0x" << std::hex << itemInUseTypeHash << std::dec;
    PLAYBACK_WORLD_SHORT_SLOTS(PLAYBACK_TEXT_INT)
    PLAYBACK_WORLD_FULL_SLOTS(PLAYBACK_TEXT_INT)
    PLAYBACK_WORLD_OFFSETS(PLAYBACK_TEXT_INT)
    PLAYBACK_WORLD_VAS(PLAYBACK_TEXT_VA)
#undef PLAYBACK_TEXT_READY
#undef PLAYBACK_TEXT_INT
#undef PLAYBACK_TEXT_VA
    return os.str();
}

#undef PLAYBACK_WORLD_READINESS
#undef PLAYBACK_WORLD_SHORT_SLOTS
#undef PLAYBACK_WORLD_FULL_SLOTS
#undef PLAYBACK_WORLD_OFFSETS
#undef PLAYBACK_WORLD_VAS

} // namespace playback::platform::android
