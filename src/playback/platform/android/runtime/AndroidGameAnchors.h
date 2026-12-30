#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "playback/platform/android/runtime/AndroidPacketAnchors.h"

namespace playback::platform::android {

// Runtime-resolved ARM64 anchors for Minecraft Bedrock Android (libminecraftpe.so).
// Populated via ELF64 program headers, Itanium RTTI, and bit-level ARM64 instruction decoding.
struct AndroidGameAnchors {
    // Image metadata
    bool        mcpeFound = false;
    std::string mcpePath;
    std::string buildIdHex;
    std::string majorLine = "unknown";
    uintptr_t   loadBias  = 0;
    size_t      imageSize = 0;
    uintptr_t   textStart = 0;
    uintptr_t   textEnd   = 0;
    double      resolveMs = 0.0;

    // Primary RTTI vtables (offset_to_top == 0, pointing to slot 0)
    uintptr_t   vtableClientInstance   = 0;
    uintptr_t   vtableMinecraftGame    = 0;
    uintptr_t   vtableMinecraft        = 0;
    uintptr_t   vtableLevel            = 0;
    uintptr_t   vtableServerLevel      = 0;
    uintptr_t   vtableMultiPlayerLevel = 0;
    std::string clientLevelRttiClass;
    uintptr_t   vtableDimension       = 0;
    uintptr_t   vtableBlockSource     = 0;
    uintptr_t   vtableStringByteInput = 0;
    uintptr_t   vtableCompoundTag     = 0;
    uintptr_t   vtableItemStack       = 0;
    uintptr_t   vtableItemStackBase   = 0;
    uintptr_t   vtableTheEndDimension = 0;
    uintptr_t   vtableLocalPlayer     = 0;
    uintptr_t   vtableServerPlayer    = 0;
    uintptr_t   vtablePlayer          = 0;
    uintptr_t   vtableActor           = 0;
    uintptr_t   vtableSceneStack      = 0;
    uintptr_t   vtableOptions         = 0;
    std::string optionsRttiClass;
    uintptr_t   vtableLevelRenderer        = 0;
    uintptr_t   vtableLevelRendererPlayer  = 0;
    uintptr_t   vtableLevelRendererCamera  = 0;
    uintptr_t   vtableLoopbackPacketSender = 0;
    uintptr_t   vtableReadOnlyBinaryStream = 0;
    uintptr_t   vtableBinaryStream         = 0;
    uintptr_t   vtableNetEventCallback     = 0;
    uintptr_t   vtableClientNetworkHandler = 0;
    std::string clientNetworkHandlerRttiClass;
    uintptr_t   vtableSoundSystemFMOD       = 0;
    uintptr_t   vtableBgfxRendererContextGL = 0;
    uintptr_t   vtablePacket                = 0;
    uintptr_t   vtableGuiData               = 0;

    // Primary vtable slot counts
    int ciSlotCount              = 0;
    int mgSlotCount              = 0;
    int mcSlotCount              = 0;
    int levelSlotCount           = 0;
    int serverLevelSlotCount     = 0;
    int clientLevelSlotCount     = 0;
    int dimensionSlotCount       = 0;
    int blockSourceSlotCount     = 0;
    int theEndDimensionSlotCount = 0;
    int lpSlotCount              = 0;
    int serverPlayerSlotCount    = 0;
    int playerSlotCount          = 0;
    int actorSlotCount           = 0;
    int sceneStackSlotCount      = 0;
    int optionsSlotCount         = 0;
    int lrSlotCount              = 0;
    int lrpSlotCount             = 0;
    int lrcSlotCount             = 0;
    int lpsSlotCount             = 0;
    int necSlotCount             = 0;
    int cnhSlotCount             = 0;
    int ssfSlotCount             = 0;
    int bgfxGlSlotCount          = 0;

    // Core engine & lifecycle anchors
    int       ciUpdateSlot                = -1;
    uintptr_t ciUpdateVa                  = 0;
    uintptr_t scopedItemRegistryCtorVa    = 0;
    uintptr_t scopedItemRegistryDtorVa    = 0;
    uintptr_t itemRegistryGetVa           = 0;
    uintptr_t weakPtrReleaseWeakVa        = 0;
    int       ciGetLocalPlayerSlot        = -1;
    uintptr_t ciGetLocalPlayerVa          = 0;
    int       ciGetMinecraftGameSlot      = -1;
    uintptr_t ciGetMinecraftGameVa        = 0;
    int32_t   ciMinecraftGameOff          = -1;
    int       ciGetLevelSlot              = -1;
    int       ciGetLevelConstSlot         = -1;
    uintptr_t ciGetLevelVa                = 0;
    uintptr_t ciGetLevelConstVa           = 0;
    uintptr_t mcGetLevelVa                = 0;
    int32_t   mcLevelOff                  = -1;
    int       ciIsLeaveGameDoneSlot       = -1;
    uintptr_t ciIsLeaveGameDoneVa         = 0;
    int       levelIsLeaveGameDoneSlot    = -1;
    int32_t   ciMinecraftOff              = -1;
    int       ciGetOptionsSlot            = -1;
    int       ciGetOptionsConstSlot       = -1;
    uintptr_t ciGetOptionsVa              = 0;
    uintptr_t ciGetOptionsConstVa         = 0;
    int32_t   ciOptionsOff                = -1;
    int       ciGetLevelRendererSlot      = -1;
    uintptr_t ciGetLevelRendererVa        = 0;
    int32_t   ciLevelRendererOff          = -1;
    int       ciSetCameraEntitySlot       = -1;
    uintptr_t ciSetCameraEntityVa         = 0;
    int       ciGetCameraEntitySlot       = -1;
    uintptr_t ciGetCameraEntityVa         = 0;
    int32_t   ciCameraEntityOff           = -1;
    int       ciSetCameraTargetEntitySlot = -1;
    uintptr_t ciSetCameraTargetEntityVa   = 0;
    int       ciGetCameraTargetEntitySlot = -1;
    uintptr_t ciGetCameraTargetEntityVa   = 0;
    int32_t   ciCameraTargetEntityOff     = -1;
    int       ciIsInGameSlot              = -1;
    uintptr_t ciIsInGameVa                = 0;
    int       ciIsShowingMenuSlot         = -1;
    uintptr_t ciIsShowingMenuVa           = 0;
    // CI thunks comparing the top screen to progress_screen / world_loading_progress_screen.
    int       ciIsProgressScreenSlot             = -1;
    uintptr_t ciIsProgressScreenVa               = 0;
    int       ciIsWorldLoadingProgressScreenSlot = -1;
    uintptr_t ciIsWorldLoadingProgressScreenVa   = 0;
    int       ciRequestLeaveGameSlot             = -1;
    uintptr_t ciRequestLeaveGameVa               = 0;
    int       ciRequestLeaveGameAsyncSlot        = -1;
    uintptr_t ciRequestLeaveGameAsyncVa          = 0;
    int       ciGetGuiDataSlot                   = -1;
    uintptr_t ciGetGuiDataVa                     = 0;
    int32_t   ciGuiDataOff                       = -1;
    int32_t   guiDataScaleOff                    = -1;
    int       ciOnGameEventNotificationSlot      = -1;
    uintptr_t ciOnGameEventNotificationVa        = 0;
    // ClientInstance::onTick body. Secondary vtable (offset_to_top -0x60) slot 5 is a
    // `sub x0,x0,#0x60; b <body>` thunk; this is the branch target. Optional.
    uintptr_t clientInstanceOnTickVa = 0;

    uintptr_t mcUpdateVa = 0;
    // MinecraftGame::updateGraphics, sole xref of "Minecraft Game - Frame update". Not a vtable
    // slot, and distinct from mcUpdateVa (Minecraft::update). Optional: a miss is a note.
    uintptr_t mcUpdateGraphicsVa = 0;
    // MinecraftGame::_update, vtable slot 3 and sole xref of "Main app outer update". Optional.
    uintptr_t mcOuterUpdateVa       = 0;
    int       mcSetSimTimePauseSlot = -1;
    uintptr_t mcSetSimTimePauseVa   = 0;
    int       levelSetSimPausedSlot = -1;
    uintptr_t levelSetSimPausedVa   = 0;
    int       mcSetSimTimeScaleSlot = -1;
    uintptr_t mcSetSimTimeScaleVa   = 0;
    int       mcGetSimPausedSlot    = -1;
    uintptr_t mcGetSimPausedVa      = 0;
    int32_t   mcSimTimerOff         = -1;
    bool      timerInlined          = false;
    uintptr_t timerGetTimeScaleVa   = 0;
    uintptr_t timerSetTimeScaleVa   = 0;
    // Timer::advanceTime, the client tick clock ClientInstance::update calls twice. Optional.
    uintptr_t timerAdvanceTimeVa = 0;
    // SubChunk state at +0x18: `ldr w0,[x0,#0x18]; ret` then `str w1,[x0,#0x18]; ret`. Optional.
    uintptr_t subChunkStateGetVa     = 0;
    uintptr_t subChunkStateSetVa     = 0;
    int32_t   timerTimeScaleOff      = -1;
    int32_t   timerTicksPerSecondOff = -1;
    int32_t   timerTicksOff          = -1;
    int32_t   timerAlphaOff          = -1;
    int32_t   timerPassedTimeOff     = -1;

    int       levelTickSlot = -1;
    uintptr_t levelTickVa   = 0;
    // Level::setTime(int), self-discovered from LegacyClientNetworkHandler::handle(SetTimePacket).
    int       levelSetTimeSlot = -1;
    uintptr_t levelSetTimeVa   = 0;
    // ClientLevel time-manager pointer. Level::setTime's `blr` loads a ClientLevel vtable slot
    // (`ldr xN,[xM,#slot*8]; blr xN`); that slot's function is `ldr x0,[x0,#imm]; ret`, and the
    // immediate is this offset. setTime is not null safe, so the runtime checks the field before
    // the call. Optional: a miss is a note, and an unresolved offset stays -1.
    int32_t levelTimeManagerOff = -1;
    // Daylight / WorldClock stop chain. Optional: misses are notes, never resolution errors.
    // TickTimeManagerClient getter loads control-block pointer at tickTimeManagerClockCtrlOff and
    // raw WorldClockRegistry* at tickTimeManagerClockRegistryOff; WorldClockRegistry stores sorted
    // key/value vector pairs at worldClockRegistryKeysOff / worldClockRegistryValuesOff; each
    // WorldClock holds its stopped bool at worldClockStoppedFlagOff and toggles it via
    // worldClockSetStoppedVa.
    int32_t   tickTimeManagerClockCtrlOff     = -1;
    int32_t   tickTimeManagerClockRegistryOff = -1;
    int32_t   worldClockRegistryKeysOff       = -1;
    int32_t   worldClockRegistryValuesOff     = -1;
    int32_t   worldClockStoppedFlagOff        = -1;
    uintptr_t worldClockSetStoppedVa          = 0;
    int       serverLevelSubTickSlot          = -1;
    uintptr_t serverLevelSubTickVa            = 0;
    uintptr_t clientLevelTickVa               = 0;

    int       sceneStackGetTopScreenNameSlot     = -1;
    uintptr_t sceneStackGetTopScreenNameVa       = 0;
    int       ciGetCurrentSceneStackSlot         = -1;
    uintptr_t ciGetCurrentSceneStackVa           = 0;
    int       sceneStackSchedulePopSlot          = -1;
    uintptr_t sceneStackSchedulePopVa            = 0;
    int       sceneStackGetScheduledPopCountSlot = -1;
    uintptr_t sceneStackGetScheduledPopCountVa   = 0;
    int32_t   sceneStackIsOnSceneStackSlot       = -1;
    uint64_t  sceneStackIsOnSceneStackVa         = 0;

    // Client-level forwarding entry and the BlockSource path used by InGamePlayScreen::_pick.
    int       levelFetchEntitySlot           = -1;
    uintptr_t levelFetchEntityVa             = 0;
    uintptr_t actorGetDimensionBlockSourceVa = 0;
    int       dimGetBlockSourceSlot          = -1;
    uintptr_t dimGetBlockSourceVa            = 0;
    int32_t   dimBlockSourceOff              = -1;
    int       blockSourceGetBlockEntitySlot  = -1;
    uintptr_t blockSourceGetBlockEntityVa    = 0;
    int       blockSourceClipParamsSlot      = -1;
    int       blockSourceClipSlot            = -1;
    uintptr_t blockSourceClipVa              = 0;
    int            blockSourceGetDimensionIdSlot{-1};
    std::uintptr_t blockSourceGetDimensionIdVa{0};
    std::ptrdiff_t blockSourceDimensionOff{-1};
    int            blockSourceGetLevelSlot{-1};
    std::uintptr_t blockSourceGetLevelVa{0};
    std::ptrdiff_t blockSourceLevelOff{-1};
    int32_t        blockSourceGetBlockSlot      = -1;
    uint64_t       blockSourceGetBlockVa        = 0;
    int32_t        blockSourceGetExtraBlockSlot = -1;
    uint64_t       blockSourceGetExtraBlockVa   = 0;
    uintptr_t hitResultWeakRefReleaseVa      = 0;

    // Persistent block and item NBT extraction
    int32_t   levelBlockPaletteOff        = -1;
    int       levelGetBlockPaletteSlot    = -1;
    uintptr_t blockPaletteGetBlockVa      = 0;
    int       blockPaletteIsHashedSlot    = -1;
    int       blockPaletteGetBlockSlot    = -1;
    int32_t   blockPaletteSeqVecOff       = -1;
    uintptr_t blockGetSerializationIdVa   = 0;
    int32_t   blockSerializationIdOff              = -1;
    int32_t   blockSerializationIdHashForNetworkOff = -1;
    int       compoundTagWriteSlot      = -1;
    uintptr_t compoundTagWriteVa        = 0;
    uintptr_t nbtIoWriteVa              = 0;
    uintptr_t itemStackBaseSaveVa       = 0;

    // Persistent updates share the binary NBT reader and the owning tag's deleting destructor.
    uintptr_t nbtIoReadVa                  = 0;
    uintptr_t compoundTagDeletingDtorVa    = 0;
    uintptr_t tryGetBlockFromNbtVa         = 0;
    int       blockSourceSetBlockSlot      = -1;
    uintptr_t blockSourceSetBlockVa        = 0;
    int       blockSourceSetExtraBlockSlot = -1;
    uintptr_t blockSourceSetExtraBlockVa   = 0;
    int       levelGetRuntimeEntitySlot    = -1;
    uintptr_t levelGetRuntimeEntityVa      = 0;
    uintptr_t levelGetRuntimeEntityImplVa  = 0;
    int       levelGetRuntimeActorListSlot = -1;
    uintptr_t levelGetRuntimeActorListVa   = 0;
    int32_t   levelRuntimeActorMgrOff      = -1;
    int32_t   levelRuntimeActorListOff     = -1;
    int       levelForEachPlayerSlot       = -1;
    uintptr_t levelForEachPlayerVa         = 0;
    int       levelForEachPlayerConstSlot  = -1;
    uintptr_t levelForEachPlayerConstVa    = 0;
    int       levelGetActiveUsersSlot      = -1;
    uintptr_t levelGetActiveUsersVa        = 0;
    int32_t   levelGameplayUserMgrOff      = -1;
    int32_t   levelGetLevelIdSlot          = -1;
    uint64_t  levelGetLevelIdVa            = 0;
    int32_t   levelIdOff                   = -1;
    uintptr_t itemStackBaseLoadVa          = 0;
    uintptr_t itemStackFromTagVa           = 0;
    uintptr_t itemStackDtorVa              = 0; // D1: caller owns the sret storage.
    int       actorSetArmorSlot            = -1;
    uintptr_t actorSetArmorVa              = 0;
    int       actorSetCarriedItemSlot      = -1;
    uintptr_t actorSetCarriedItemVa        = 0;
    int       actorSetOffhandSlotSlot      = -1;
    uintptr_t actorSetOffhandSlotVa        = 0;

    // Observer skin and HUD mirroring
    uintptr_t playerGetSkinVa             = 0;
    int32_t   playerSkinOff               = -1;
    int32_t   playerClientSubIdOff        = -1;
    uintptr_t playerUpdateSkinVa          = 0;
    uintptr_t playerGetSuppliesVa         = 0;
    int32_t   playerSuppliesOff           = -1;
    int32_t   playerInventorySelectedOff  = -1;
    uintptr_t playerInventorySelectSlotVa = 0;
    int32_t   playerInventoryContainerOff = -1;
    uintptr_t vtableInventory             = 0;
    int       inventoryGetItemSlot        = -1;
    int       inventorySetItemSlot        = -1;
    uintptr_t playerGetGameTypeVa         = 0;
    uintptr_t gameTypeComponentReadVa     = 0;
    int       playerSetGameTypeSlot       = -1;
    int       levelGetDefaultGameTypeSlot = -1;

    // ItemInUseComponent layout
    uint32_t itemInUseTypeHash    = 0;
    int32_t  itemInUsePayloadOff  = -1;
    int32_t  itemInUseStride      = -1;
    int32_t  itemInUseItemOff     = -1;
    int32_t  itemInUseDurationOff = -1;

    // Camera & actor anchors
    int       actorIsAliveSlot                 = -1;
    uintptr_t actorIsAliveVa                   = 0;
    int32_t   actorRemovedOff                  = -1;
    int       actorTryCreateAddActorPacketSlot = -1;
    uintptr_t actorTryCreateAddActorPacketVa   = 0;
    uintptr_t movementInterpolatorStopVa       = 0;
    int       actorGetPositionSlot             = -1;
    uintptr_t actorGetPositionVa               = 0;
    int32_t   actorStateVectorOff              = -1;
    int       actorGetYawLeafSlot              = -1;
    uintptr_t actorGetYawLeafVa                = 0;
    int       actorGetInterpolatedRotationSlot = -1;
    uintptr_t actorGetInterpolatedRotationVa   = 0;
    int32_t   actorRotationOff                 = -1;
    int       actorTeleportToSlot              = -1;
    uintptr_t actorTeleportToVa                = 0;
    uintptr_t playerTeleportToVa               = 0;
    uintptr_t localPlayerTeleportToVa          = 0;
    uintptr_t lpLocalPlayerTurnVa              = 0;
    uintptr_t lpApplyTurnDeltaVa               = 0;
    // Dimension::getDimensionId() (ldr w0,[x0,#off]; ret). Kept for diagnostics. The local
    // player's dimension id is not an Actor field on 1.26.60.4, so actorDimensionOff stays
    // unresolved and the reader uses dimensionTypeGetterVa instead.
    int32_t   actorDimensionOff  = -1;
    int       dimensionGetIdSlot = -1;
    uintptr_t dimensionGetIdVa   = 0;
    int32_t   dimensionIdOff     = -1;
    // Dimension::getTimeOfDay(int, float). Dimension vtable slot converting tick time into sky
    // phase via `mov w?, #24000`, `fdiv`, and `fmov s?, #0.25`. Optional.
    int       dimensionGetTimeOfDaySlot = -1;
    uintptr_t dimensionGetTimeOfDayVa   = 0;
    // TheEndDimension::tick and mEndDragonFight offset. Resolved via TheEndDimension RTTI vtable,
    // "DragonFight" deserialize xref, and super-calling Dimension::tick override. Optional.
    int       theEndDimensionTickSlot       = -1;
    uintptr_t theEndDimensionTickVa         = 0;
    int32_t   theEndDimensionDragonFightOff = -1;
    // ClientLevel::getDimension(DimensionType) -> WeakRef<Dimension>. Prefer the second of the
    // adjacent create/lookup thunks matching the 4-insn prefix
    // `ldr x9,[x0,#imm]; and x1,x1,#imm; ldr x0,[x9,#imm]; b <shared>`. Optional.
    int       clientLevelGetDimensionSlot = -1;
    uintptr_t clientLevelGetDimensionVa   = 0;
    // Optional server dimension request chain and paged component layouts.
    int       serverLevelGetOrCreateDimensionSlot   = -1;
    uintptr_t serverLevelGetOrCreateDimensionVa     = 0;
    int       serverLevelGetPlayerByUuidSlot        = -1;
    uintptr_t serverLevelGetPlayerByUuidVa          = 0;
    int       serverPlayerChangeDimensionSlot       = -1;
    uintptr_t serverPlayerChangeDimensionVa         = 0;
    int       levelRequestPlayerChangeDimensionSlot = -1;
    uintptr_t levelRequestPlayerChangeDimensionVa   = 0;
    int32_t   dimensionWaitComponentStride          = -1;
    int32_t   userEntityIdComponentStride           = -1;
    int32_t   userEntityIdUuidOff                   = -1;
    // Dimension::mWeather and the Weather rain/lightning targets. The pointer is the `str` written
    // immediately after the `bl` to the Weather constructor in the Dimension constructor (the
    // constructor VA comes from that `bl`, never from a store inside the constructor); the targets
    // are the two `str s0` immediates in the Weather vtable slot that stores both. Resolve only.
    // Optional.
    int32_t dimensionWeatherOff       = -1;
    int32_t weatherRainTargetOff      = -1;
    int32_t weatherLightningTargetOff = -1;
    int32_t weatherFogLevelOff        = -1;
    std::uintptr_t blockSourceGetBiomeVa{0};
    std::uintptr_t biomeGetTemperatureVa{0};
    int32_t        levelGetBiomeRegistrySlot = -1;
    uint64_t       biomeRegistryLookupByIdVa = 0;
    int32_t        biomeRegistryVecOff       = -1;
    int32_t        biomeRainOff              = -1;
    // int(Actor*) that reads DimensionTypeComponent. Self-discovered; 0 if unresolved.
    // x0 is the Actor pointer: registry at actor+0x10, entity id at actor+0x18. The body ends in
    // `ldr w0, [x8, x9, lsl #2]` (0xB8697900). Missing the component aborts, so the caller probes
    // the entt layout first and only invokes this for a component that is already present.
    uintptr_t dimensionTypeGetterVa = 0;
    int       actorLerpMotionSlot   = -1;
    uintptr_t actorLerpMotionVa     = 0;
    uintptr_t actorSetPosVa         = 0;
    uintptr_t actorSetPosImplVa     = 0;
    uintptr_t actorSetRotVa         = 0;
    uintptr_t actorSetNameTagVa     = 0;
    uintptr_t actorGetPosPrevVa     = 0;
    uintptr_t actorGetPosDeltaVa    = 0;

    int32_t   lrLevelRendererPlayerOff   = -1;
    uintptr_t lrGetLevelRendererPlayerVa = 0;
    int       lrcCameraPosUpdaterSlot    = -1;
    uintptr_t lrcCameraPosUpdaterVa      = 0;
    int32_t   lrcCameraPosOff            = -1;
    int32_t   lrcCameraTargetPosOff      = -1;
    int       lrpPreRenderUpdateSlot     = -1;
    uintptr_t lrpPreRenderUpdateVa       = 0;
    // LevelRendererPlayer::tickRain, unique LRP vtable slot referencing "ambient.weather.rain".
    // Optional.
    int       lrpTickRainSlot  = -1;
    uintptr_t lrpTickRainVa    = 0;
    int       lrcRenderSlot    = -1;
    uintptr_t lrcRenderVa      = 0;
    uintptr_t lrpGetFovVa      = 0;
    uintptr_t lrpSetupCameraVa         = 0;
    int32_t   lrpCameraPosOff          = -1;
    int32_t   lrpCameraTargetPosOff    = -1;
    int32_t   lrpNegCameraTargetPosOff = -1;
    int32_t   lrpViewMatrixOff         = -1;
    int32_t   lrpCameraForwardOff      = -1;
    int32_t   lrpCameraUpOff           = -1;
    std::ptrdiff_t lrpCameraUnderLiquidOff{-1};
    uintptr_t lrRenderLevelVa  = 0;
    // ParticleSystemEngine::tick, the steady_clock stamp just after a now() stub. Optional.
    uintptr_t particleEngineTickVa = 0;
    uintptr_t particleEngineRenderVa                = 0;
    uintptr_t particleSystemEngineRenderVa          = 0;
    uintptr_t particleEngineRenderCustomParticlesVa = 0;
    // ItemInHandRenderer::tick, the first `bl` after the onTick body loads ItemInHandRenderer*
    // from the main vtable at +0x5C8. Optional.
    uintptr_t itemInHandRendererTickVa = 0;
    int32_t   itemInHandStateOwnerOff       = -1;
    int32_t   itemInHandStateVtableOff      = -1;
    int32_t   itemInHandLastTimeOff         = -1;
    int32_t   itemInHandElapsedOff          = -1;
    int32_t   itemInHandHeightOff           = -1;
    int32_t   itemInHandOldHeightOff        = -1;
    int32_t   itemInHandOffHandHeightOff    = -1;
    int32_t   itemInHandOldOffHandHeightOff = -1;

    // Frame interpolation and camera roll
    // Inline scalar: valid alpha offset, index offset -1 and both accessor VAs zero.
    uintptr_t screenContextSetFrameAlphaVa  = 0;
    uintptr_t screenContextGetFrameAlphaVa  = 0;
    int32_t   screenContextFrameAlphaOff    = -1;
    int32_t   screenContextFrameAlphaIdxOff = -1;
    uintptr_t matrixStackGetTopVa           = 0;
    uintptr_t cameraUpdateVa                = 0;

    // First-person hands
    uintptr_t inGamePlayScreenRenderVa                 = 0;
    uintptr_t inGamePlayScreenRenderLevelVa            = 0;
    uintptr_t inGamePlayScreenShouldRenderItemInHandVa = 0;
    uintptr_t inGamePlayScreenRenderItemInHandVa       = 0;
    uintptr_t itemInHandRendererRenderVa               = 0;

    int       optionsSetPlayerViewPerspectiveSlot = -1;
    uintptr_t optionsSetPlayerViewPerspectiveVa   = 0;
    int       optionsGetPlayerViewPerspectiveSlot = -1;
    uintptr_t optionsGetPlayerViewPerspectiveVa   = 0;
    int32_t   optIdHideHud                        = -1;
    int       optionsGetHideHudSlot               = -1;
    uintptr_t optionsGetHideHudVa                 = 0;
    uintptr_t hudTouchControlsVisibleVa           = 0; // Optional: 1=visible, 0=hidden.
    int       optionsSetHideHudSlot               = -1;
    uintptr_t optionsSetHideHudVa                 = 0;

    // Main-menu & ScreenModel anchors
    uintptr_t vtableMinecraftScreenController  = 0;
    uintptr_t vtableStartMenuScreenController  = 0;
    uintptr_t vtableMinecraftScreenModel       = 0;
    int       mscSlotCount                     = 0;
    int       smscSlotCount                    = 0;
    int       msmSlotCount                     = 0;
    int       mscTickSlot                      = -1;
    uintptr_t mscTickVa                        = 0;
    int       smscTickSlot                     = -1;
    uintptr_t smscTickVa                       = 0;
    int32_t   mscScreenModelOff                = -1;
    uintptr_t msmStartLocalServerAsyncVa       = 0;
    uintptr_t levelSettingsDefaultCtorVa       = 0;
    uintptr_t levelSettingsFromLevelDataCtorVa = 0;
    uintptr_t levelSettingsDtorVa              = 0;
    uint32_t  levelSettingsCheatsEnabledOff      = 0;
    uint32_t  levelSettingsCommandsEnabledOff    = 0;
    uint32_t  levelSettingsDefaultPermissionsOff = 0;

    // IGameServerStartup, MinecraftGame & LevelListCache anchors
    int32_t   mgGameServerStartupOff           = -1;
    uintptr_t vtableMinecraftGameServerStartup = 0;
    uintptr_t igssCanStartLocalServerVa        = 0;
    uintptr_t igssStartLocalServerAsyncVa      = 0;
    uintptr_t igssIsInServerVa                 = 0;
    int       mgGetLevelListCacheSlot          = -1;
    uintptr_t mgGetLevelListCacheVa            = 0;
    int32_t   mgLevelListCacheOff              = -1;
    int       mgGetServerInstanceSlot          = -1;
    uintptr_t mgGetServerInstanceVa            = 0;
    int32_t   mgServerInstanceOff              = -1;
    int       mgIsInServerSlot                 = -1;
    uintptr_t mgIsInServerVa                   = 0;
    uintptr_t vtableLevelListCache             = 0;
    int       llcSlotCount                     = 0;
    int       llcDeleteLevelSlot               = -1;
    int       llcRefreshLevelSlot              = -1;
    int       llcHasLevelWithIdSlot            = -1;
    int       llcGetBasePathSlot               = -1;

    // Network & packet anchors
    int       loopbackIsInitializedSlot = -1;
    int       loopbackSendSlot          = -1;
    uintptr_t loopbackSendVa            = 0;
    int       loopbackSendToServerSlot  = -1;
    uintptr_t loopbackSendToServerVa    = 0;
    int       loopbackSendToClientSlot  = -1;
    uintptr_t loopbackSendToClientVa    = 0;

    int     packetGetIdSlot   = -1;
    int     packetGetNameSlot = -1;
    int     packetGetSerializationModeSlot{-1};
    int     packetSetSerializationModeSlot{-1};
    int     packetWriteWithModeSlot   = -1;
    int     packetWriteWithCtxSlot    = -1;
    int     packetWriteSlot           = -1;
    int     packetReadWithCtxSlot     = -1;
    int     packetReadWithCtxImplSlot = -1;
    int     packetReadSlot            = -1;
    int     packetReadImplSlot        = -1;
    int32_t packetHandlerOff          = -1;
    int     dispatcherHandleSlot      = -1;

    uintptr_t mcPacketsCreatePacketVa = 0;

    int       necMovePlayerSlot      = -1;
    uintptr_t cnhHandleMovePlayerVa  = 0;
    int       necLevelChunkSlot      = -1;
    uintptr_t cnhHandleLevelChunkVa  = 0;
    int       necSetTimeSlot         = -1;
    uintptr_t cnhHandleSetTimeVa     = 0;
    int       necStartGameSlot       = -1;
    uintptr_t cnhHandleStartGameVa   = 0;
    int       necAddActorSlot        = -1;
    uintptr_t cnhHandleAddActorVa    = 0;
    int       necAddPlayerSlot       = -1;
    uintptr_t cnhHandleAddPlayerVa   = 0;
    int       necPlayerAuthInputSlot = -1;

    // Both LegacyClientNetworkHandler libc++ map sizes are required for pending chunk load gating.
    int32_t lcnhPendingChunksSizeOff     = -1;
    int32_t lcnhDeferredCallbacksSizeOff = -1;

    // Native Bedrock JSON UI anchors (optional)
    uintptr_t vtableScreenController      = 0;
    size_t    scSlotCount                 = 0;
    uintptr_t vtablePauseScreenController = 0;
    size_t    pscSlotCount                = 0;
    uintptr_t vtableHudScreenController   = 0;
    size_t    hscSlotCount                = 0;

    int       scTickSlot               = -1;
    int       scHandleEventSlot        = -1;
    int       scBind4Slot              = -1;
    uintptr_t scHandleEventVa          = 0;
    uintptr_t scBind4Va                = 0;
    uintptr_t hscTickVa                = 0;
    uint64_t  hscShowSurvivalUiVa      = 0;
    uint64_t  actorIsSpectatorVa       = 0;
    int32_t   hscIsCreativeOff         = -1;
    int32_t   hscIsSpectatorOff        = -1;
    uintptr_t uiPropertyBagSetBoolVa   = 0;
    uintptr_t uiPropertyBagSetStringVa = 0;
    int       msmLeaveScreenSlot       = -1;
    uintptr_t msmLeaveScreenVa         = 0;

    // HUD name-tag & container keep-open anchors (optional)
    uintptr_t              vtableRemotePlayer              = 0;
    uintptr_t              vtableActorRenderDispatcher     = 0;
    uintptr_t              ardExtractRenderTextObjectsVa   = 0;
    uintptr_t              vtableContainerScreenController = 0;
    int                    containerIsStillValidSlot       = -1;
    std::vector<uintptr_t> containerIsStillValidVas;

    // ScreenView::render & ParticleSystemEngine time anchors (optional)
    uintptr_t vtableUIScene                 = 0;
    uintptr_t steadyClockNowPltVa           = 0;
    int       uiSceneRenderSlot             = -1;
    uintptr_t screenViewRenderVa            = 0;
    int32_t   screenViewCurrentTimeOff      = -1;
    int32_t   particleEngineInitializedOff  = -1;
    int32_t   particleEngineLastTickTimeOff = -1;

    // Export frame & ClientInstance throttling anchors (optional)
    int32_t   mgGameRendererOff                = -1;
    uintptr_t gameRendererRenderCurrentFrameVa = 0;
    uintptr_t gameRendererSetLowFreqUIRenderVa = 0;
    int32_t   gameRendererLowFreqUIRenderOff   = -1;
    int       ciSetThrottlingSlot              = -1;
    uintptr_t ciSetThrottlingVa                = 0;
    int32_t   ciThrottlingEnabledOff           = -1;
    int32_t   ciThrottlingTickFreqOff          = -1;
    int32_t   ciThrottlingRenderFreqOff        = -1;

    // Solid sky SceneClearPass and LevelRendererCamera anchors (optional)
    uintptr_t sceneClearPassCreateVa     = 0;
    int32_t   sceneClearPassNameArgIndex = -1;
    uintptr_t sceneClearPassExecuteVa    = 0;
    uintptr_t bgfxSetViewClearVa         = 0;
    uintptr_t lrcRenderSkyVa             = 0;
    uintptr_t lrcRenderCloudsVa          = 0;

    // Particle clearing anchors (optional)
    uintptr_t vtableParticleEngine        = 0;
    uintptr_t particleEngineClearVa       = 0;
    int32_t   lrParticleEngineOff         = -1;
    uintptr_t vtableParticleSystemEngine  = 0;
    uintptr_t particleSystemEngineClearVa = 0;
    int32_t   lrParticleSystemEngineOff   = -1;

    // RenderChunk cleanup & rebuild anchors (optional)
    uintptr_t renderChunkClearMeshDataVa = 0;
    uintptr_t renderChunkGeometryResetVa = 0;
    uintptr_t renderChunkEndRebuildVa    = 0;

    // SoundSystemFMOD NRT anchors (optional)
    int       ssfUpdateThunkSlot     = -1;
    uintptr_t ssfUpdateThunkVa       = 0;
    int32_t   ssfFmodSystemOff       = -1;
    int       ssfUpdateSlot          = -1;
    uintptr_t ssfUpdateVa            = 0;
    int32_t   ssfEnabledOff          = -1;
    int       ssfStreamPauseSlot     = -1;
    uintptr_t ssfStreamPauseVa       = 0;
    int       ssfSetOutputDeviceSlot = -1;
    uintptr_t ssfSetOutputDeviceVa   = 0;
    int       ssfEnableSlot          = -1;
    uintptr_t ssfEnableVa            = 0;
    int       ssfLoadFromMemorySlot  = -1;
    uintptr_t ssfLoadFromMemoryVa    = 0;

    // FMOD 3D playback fallback (optional)
    int       ssfPlayAtSlot                     = -1;
    uintptr_t ssfPlayAtVa                       = 0;
    uintptr_t fmodChannelSet3DAttributesPltVa   = 0;
    uintptr_t fmodSoundSet3DMinMaxDistancePltVa = 0;

    // Entity render & live pose anchors (A5.4, optional)
    uintptr_t actorRenderDispatcherRender6Va = 0;
    uintptr_t actorRenderDispatcherRender5Va = 0;
    uintptr_t actorRenderDispatcherRender3Va = 0;
    uintptr_t actorRenderDispatcherGetRendererVa = 0;
    int32_t   actorGetRendererIdSlot             = -1;
    int32_t   actorRendererIdOff                 = -1;
    uintptr_t actorSetActorRendererIdVa          = 0;
    uintptr_t hashedStringMoveAssignVa           = 0;
    uintptr_t hashedStringCopyAssignVa           = 0;

    // Optional first-person effects and map rendering.
    uintptr_t fullScreenEffectRendererRenderVa  = 0;
    uintptr_t playerIsScopingVa                 = 0;
    int32_t   playerItemInUseOff                = -1;
    uintptr_t actorGetEffectVa                  = 0;
    uintptr_t actorHasEffectVa                  = 0;
    int       playerPortalEffectTimeOff         = -1;
    int       playerOPortalEffectTimeOff        = -1;
    uintptr_t hudVignetteRendererRenderVa       = 0;
    int32_t   hudVignetteBrightnessOff          = -1; // Optional: HudVignetteRenderer brightness float offset
    uintptr_t uiControlGetPropertyBagVa         = 0;  // Optional: UIControl::getPropertyBag()
    uintptr_t jsonValueIsNullVa                 = 0;  // Optional: Json::Value::isNull() const
    uintptr_t jsonValueIsObjectVa               = 0;  // Optional: Json::Value::isObject() const
    uintptr_t jsonValueIsMemberVa               = 0;  // Optional: Json::Value::isMember(char const*) const
    uintptr_t jsonValueIndexVa                  = 0;  // Optional: Json::Value::operator[](char const*)
    uintptr_t jsonValueIsNumericVa              = 0;  // Optional: Json::Value::isNumeric() const
    uintptr_t jsonValueAsFloatVa                = 0;  // Optional: Json::Value::asFloat(float) const
    uintptr_t jsonValueCtorDoubleVa             = 0;  // Optional: Json::Value::Value(double)
    uintptr_t jsonValueMoveAssignVa             = 0;  // Optional: Json::Value::operator=(Json::Value&&)
    uintptr_t jsonValueDtorVa                   = 0;  // Optional: Json::Value::~Value()
    uintptr_t jsonValueRemoveMemberVa           = 0;  // Optional: Json::Value::removeMember(char const*)
    uintptr_t mapItemGetMapIdVa                 = 0;
    uintptr_t onScreenEffectRenderVa            = 0;
    uintptr_t itemInHandRendererOverlayRenderVa = 0;
    uintptr_t vanillaOffsetGetCameraPosVa         = 0; // Optional: Vec3 (Actor*, float alpha)
    uintptr_t actorIsOnFireVa                   = 0; // Optional: bool (Actor const*)
    uintptr_t vanillaCameraApiTryGetPortalDataVa = 0; // Optional: PortalData (VanillaCameraAPI*)
    uintptr_t togglePerspectiveVa                = 0; // Optional: void (ClientInstance*)
    int32_t   mobEffectDurationOff               = -1; // Optional: MobEffectInstance::mDuration offset
    int32_t   uiRenderContextFillRectSlot        = -1; // Optional: MinecraftUIRenderContext::fillRectangle vtable slot index
    int32_t   clientGuiScaleSizeSlot             = -1; // Optional: ClientInstance screen-metrics getter vtable slot index
    int32_t   screenMetricsOff                   = -1; // Optional: offset returned by screen metrics helper (e.g. 0x40)
    int32_t   screenMetricsSizeOff                = -1; // Optional: Vec2 size offset loaded via ldp s0, s1 (e.g. 0x10)
    int32_t   levelGetMapSavedDataSlot            = -1; // Optional: Level::getMapSavedData(ActorUniqueID) vtable slot
    uintptr_t mapItemSavedDataGetFullDataPacketVa = 0;  // Optional: unique_ptr<Packet> MapItemSavedData::getFullDataPacket() const
    int32_t   mapItemSavedDataColorsOff           = -1; // Optional: MapItemSavedData::mColors vector offset
    uintptr_t entityGetStatusFlagVa          = 0; // Optional: bool (EntityContext const&, int)
    uintptr_t entitySetStatusFlagVa          = 0; // Optional: void (EntityContext&, int, bool)
    uintptr_t onGroundSetFlagVa              = 0; // Optional: void (EntityContext&, bool add)
    uintptr_t levelRendererPlayerBobViewVa   = 0;
    uintptr_t levelRendererPlayerGetFovWithoutGameplayVa = 0; // Optional
    int32_t   mobSwingingOff                 = -1;
    int32_t   mobSwingingHandOff             = -1;
    int32_t   mobSwingTimeOff                = -1;
    int32_t   mobAttackAnimOff               = -1;
    int32_t   mobOAttackAnimOff              = -1;
    int32_t   mobOTiltOff                    = -1;
    int32_t   mobTiltOff                     = -1;
    uintptr_t actorGetSpatialNetworkDataVa   = 0;
    int32_t   actorSpatialNetworkDataOff     = -1;
    int32_t   actorCategoriesOff             = -1;

    // Optional EnTT component access for live pose playback.
    uintptr_t fallFlyTicksAssureVa                 = 0;
    uintptr_t fallFlyTicksEmplaceRawVa             = 0;
    uintptr_t itemInUseTicksDuringMovementAssureVa = 0;
    uintptr_t itemInUseAssureVa                    = 0;
    uintptr_t itemInUseEmplaceRawVa                = 0;

    uintptr_t animCompInvalidateVa           = 0;
    uintptr_t playerSetFirstPersonAnimFlagVa = 0;
    int32_t   playerFirstPersonAnimFlagOff   = -1;
    int32_t   actorGetAnimCompSlotOff        = -1;
    int32_t   animCompChildrenOff            = -1;
    int32_t   animCompChildStride            = -1;
    int32_t   animCompChildPtrOff            = -1;
    int32_t   animCompStampOff               = -1;

    uintptr_t playerIsUsingItemVa            = 0;
    uintptr_t itemStackIsNullVa              = 0;
    uintptr_t playerInvGetSelectedItemVa     = 0;
    uintptr_t itemStackGetMaxUseDurationVa   = 0;
    uintptr_t playerStartUsingItemVa         = 0;
    uintptr_t playerStopUsingItemVa          = 0;
    int32_t   suppliesGateOff                = -1;
    bool      suppliesGateSkipIfNonZero      = false;
    int32_t   suppliesContainerOff           = -1;
    int32_t   suppliesSelectedSlotOff        = -1;
    int32_t   containerGetItemSlotOff        = -1;
    int32_t   itemGetMaxUseDurationSlotOff   = -1;
    bool      playerStartUsingItemHasSource  = false;

    // SubChunk reset & LevelChunk deserializer anchors (A5.4b, optional)
    uintptr_t subChunkResetLightsVa               = 0;
    uintptr_t subChunkResetVa                     = 0;
    uintptr_t subChunkSetBlocksToUniformVa        = 0;
    uintptr_t levelChunkDeserializeSubChunkVa     = 0;
    uintptr_t levelChunkDeserializeBiomesVa       = 0;
    uintptr_t levelChunkDeserializeBorderBlocksVa = 0;
    uintptr_t levelChunkGetSubChunkVa             = 0;
    int32_t   subChunkStride                      = -1;

    // ChunkSource, subchunk requests and render invalidation (optional)
    int32_t   dimensionChunkSourceOff                  = -1;
    int32_t   networkChunkSourceGetExistingChunkSlot   = -1;
    uintptr_t networkChunkSourceGetExistingChunkVa     = 0;
    int32_t   networkChunkSourceGetStorageSlot         = -1;
    uintptr_t networkChunkSourceGetStorageVa           = 0;
    int32_t   networkChunkSourceStorageOff             = -1;
    int32_t   clientLevelSubChunkManagerOff            = -1;
    uintptr_t clientLevelQueueSubChunkPacketVa         = 0;
    int32_t   clientLevelOnSubChunkLoadedSlot          = -1;
    uintptr_t clientLevelOnSubChunkLoadedVa            = 0;
    uintptr_t levelOnSubChunkLoadedVa                  = 0;
    int32_t   levelChunkLoadStateOff                   = -1;
    uint8_t   levelChunkStateLoadedVal                 = 0;
    std::ptrdiff_t levelChunkIsEmptyClientChunkOff     = -1;
    int32_t   levelChunkSubChunksOff                   = -1;
    int32_t   levelChunkBlockEntitiesOff               = -1;
    uintptr_t levelChunkRecomputeHeightMapVa           = 0;
    int32_t   levelRendererCoordinatorMapOff           = -1;
    int32_t   levelRendererCameraRendererOff           = -1;
    uintptr_t levelRendererGetRenderChunkCoordinatorVa = 0;
    int32_t   renderChunkCoordinatorOnAreaChangedSlot  = -1;
    uintptr_t renderChunkCoordinatorOnAreaChangedVa    = 0;
    uintptr_t renderChunkCoordinatorSetDirtyVa         = 0;
    int32_t   renderChunkCoordinatorDimTypeOff         = -1;

    // StartGame, block and item registries and custom dimensions (optional)
    int32_t   levelBlockDefinitionsOff         = -1;
    uintptr_t levelGetBlockDefinitionsVa       = 0;
    int32_t   startGamePayloadOff              = -1;
    int32_t   startGameBlockPropertiesOff      = -1;
    uintptr_t digestServerBlockPropertiesVa    = 0;
    // Custom block definition registration (Dev-P1-02 / Wave CB-1)
    int32_t   blockPropertyStride              = -1;
    int32_t   blockPropertyTagOff              = -1;
    int32_t   levelInitBlockDefsSlot           = -1;
    uintptr_t levelInitBlockDefsVa             = 0;
    int32_t   levelInitFromDefsSlot            = -1;
    uintptr_t levelInitFromDefsVa              = 0;
    int32_t   bdgBlockDefsListHeadOff          = -1;
    int32_t   blockDefNameOff                  = -1;
    uintptr_t bdgRegisterDataDrivenOneVa       = 0;
    uintptr_t bdgInitFromDefOneVa              = 0;
    uintptr_t btrSingletonVa                   = 0;
    uintptr_t btrForEachBlockTypeVa            = 0;
    uintptr_t btrLookupByNameVa                = 0;
    bool      btrLookupReturnsSret             = false;
    uintptr_t btrFinalizeStorageVa             = 0;
    uintptr_t blockTypeCreatePermsVa           = 0;
    int32_t   blockTypeNameOff                 = -1;
    int32_t   blockTypePermsOff                = -1;
    uintptr_t levelGetBlockPaletteVa           = 0;
    int32_t   blockPaletteFromRuntimeIdOff     = -1;
    uintptr_t blockPaletteInitFromDefsVa       = 0;
    uintptr_t blockPaletteCacheCompDataVa      = 0;
    uintptr_t blockCacheCompDataVa             = 0;
    int32_t   ciGetGeometryGroupSlot           = -1;
    int32_t   ciGetResourcePackMgrSlot         = -1;
    int32_t   rpmLoadSlot                      = -1;
    uintptr_t geometryLoadModelPackSyncVa      = 0;
    uintptr_t ciGetGeometryGroupVa             = 0;
    uintptr_t ciGetResourcePackMgrVa           = 0;
    uintptr_t rpmLoadVa                        = 0;
    int32_t   rpmStackOff                      = -1;
    int32_t   packInstanceStride               = -1;
    int32_t   packInstancePackOff              = -1;
    int32_t   packInstanceSubpackIdxOff        = -1;
    uintptr_t packGetResourceVa                = 0;
    bool      packGetResourceUsesStringView    = false;
    int32_t   blockDefBaseComponentsOff        = -1;
    int32_t   blockTypeComponentsOff           = -1;
    int32_t   blockComponentsOff               = -1;
    int32_t   bcsAllowModifyingOff             = -1;
    int32_t   bcsAllowReplacementOff           = -1;
    uintptr_t vtableBlockMatInstDesc           = 0;
    uintptr_t blockMatInstCtorVa               = 0;
    bool      blockMatInstInitUsesCtx          = false;
    uintptr_t blockTypeFinalizeVa              = 0;
    uintptr_t itemRegistryPacketWriteVa        = 0;
    uintptr_t itemRegistryPacketBuildVa        = 0;
    uintptr_t itemDataFromRegistryVa           = 0;
    int32_t   itemRegistryPacketItemsOff       = -1;
    int32_t   levelGetItemRegistrySlot         = -1;
    int32_t   cnhHandleItemRegistryPacketSlot  = -1;
    uintptr_t cnhHandleItemRegistryPacketVa    = 0;
    uintptr_t itemRegistryApplyVa              = 0;
    uintptr_t dimensionDataPacketWriteVa       = 0;
    int32_t   cnhHandleDimensionDataPacketSlot = -1;
    uintptr_t cnhHandleDimensionDataPacketVa   = 0;
    int32_t   dimensionHeightRangeOff          = -1;
    uintptr_t dimensionDefGroupLookupVa        = 0;
    uintptr_t dimensionDefGroupInsertVa        = 0;
    uintptr_t dimensionManagerRegisterVa       = 0;
    uintptr_t dimensionManagerRegisterFactoryVa = 0;
    int32_t   levelDimensionMgrPtrOff           = -1;
    int32_t   levelDimensionMgrSubOff           = -1;
    int32_t   dimensionManagerFactoryOff        = -1;
    int32_t   dimensionManagerDefGroupOff       = -1;
    int32_t   cnhDimensionDefGroupOff           = -1;

    // Live SubChunk and LevelChunk serialization (optional)
    uintptr_t subChunkSerializeVa                        = 0;
    uintptr_t subChunkNetworkBlockWriteCbVa              = 0;
    uintptr_t vtableVarIntDataOutput                     = 0;
    uintptr_t subChunkDeserializeVa                      = 0;
    uintptr_t subChunkIsPlaceHolderVa                    = 0;
    uintptr_t placeholderBlockLookupVa                   = 0;
    uintptr_t placeholderBlockRegVa                      = 0;
    uintptr_t placeholderBlockNameVa                     = 0;
    uintptr_t subChunkIsUniformVa                        = 0;
    int32_t   subChunkBlocksOff                          = -1;
    int32_t   subChunkStateOff                           = -1;
    int32_t   subChunkAbsoluteIndexOff                   = -1;
    uintptr_t levelChunkSerializeBiomesVa                = 0;
    bool      levelChunkSerializeBiomesIsClosure         = false;
    uintptr_t levelChunkSerializeBorderBlocksVa          = 0;
    uintptr_t levelChunkSerializeBlockEntitiesVa         = 0;
    uintptr_t levelChunkSerializeSubChunkBlockEntitiesVa = 0;
    uintptr_t levelChunkPopulateHeightMapVa              = 0;
    int32_t   levelChunkHeightMapOff                     = -1;

    // ResourcePackRepository anchors (A5.6, optional)
    int       mgGetResourcePackRepoSlot         = -1;
    uintptr_t mgGetResourcePackRepoVa           = 0;
    int32_t   mgResourcePackRepoOff             = -1;
    int       ciGetResourcePackRepoSlot         = -1;
    uintptr_t ciGetResourcePackRepoVa           = 0;
    uintptr_t vtableResourcePackRepository      = 0;
    int       rprRefreshPacksSlot               = -1;
    uintptr_t rprRefreshPacksVa                 = 0;
    int       rprIsResourcePackLoadedSlot       = -1;
    uintptr_t rprIsResourcePackLoadedVa         = 0;
    int       rprAddWorldPackSourceSlot         = -1;
    uintptr_t rprAddWorldPackSourceVa           = 0;
    int32_t   rprCurrentWorldPathOff            = -1;
    int       rprAddWorldResourcePacksSlot      = -1;
    uintptr_t rprAddWorldResourcePacksVa        = 0;
    int       rprRemovePacksLoadedFromWorldSlot = -1;
    uintptr_t rprRemovePacksLoadedFromWorldVa   = 0;

    // bgfx RendererContextGL::submit & RenderFrame->Resolution anchors (optional)
    int       bgfxGlSubmitSlot             = -1;
    uintptr_t bgfxGlSubmitVa               = 0;
    int32_t   bgfxRenderFrameResolutionOff = -1;
    int32_t   bgfxRenderFrameWidthOff      = -1;
    int32_t   bgfxRenderFrameHeightOff     = -1;
    int32_t   bgfxRenderFrameFlagsOff      = -1;
    uintptr_t bgfxGlUpdateResolutionVa     = 0;
    uintptr_t bgfxGlContextResizeVa        = 0;
    int32_t   bgfxGlBackBufferFboOff       = -1;
    int32_t   bgfxGlMsaaBackBufferFboOff   = -1;

    int       mgSetRenderingSizeSlot = -1;
    uintptr_t mgSetRenderingSizeVa   = 0;
    int       mgSetUiSizeSlot        = -1;
    uintptr_t mgSetUiSizeVa          = 0;
    bool      mgSetUiSizeTakesScale  = false;
    int       ciGetViewportInfoSlot  = -1;
    uintptr_t ciGetViewportInfoVa    = 0;
    int       ciSetViewportInfoSlot  = -1;
    uintptr_t ciSetViewportInfoVa    = 0;
    int32_t   ciViewportInfoOff      = -1;

    // Idle route, pause menu, focus state and EcoMode anchors
    uintptr_t oreUiRouterPushRouteVa       = 0;
    uintptr_t openPauseMenuVa              = 0; // Captureless std::function::__func::__invoke: void(void* unused, void* clientInstance)
    int32_t   appPlatformGetFocusStateSlot = -1;
    uintptr_t appPlatformGetFocusStateVa   = 0;
    int32_t   appFocusStateFocusedVal      = -1;
    uintptr_t vtableAppPlatform            = 0; // slot0 VA (primary vtable)
    uintptr_t vtableAppPlatformAndroid     = 0; // slot0 VA (primary vtable)
    uintptr_t optionsSetEcoModeVa          = 0;
    uintptr_t optionsGetEcoModeVa          = 0;
    int32_t   optionsSetEcoModeSlot        = -1;
    int32_t   optionsGetEcoModeSlot        = -1;
    int32_t   optionIdEcoMode              = -1;

    AndroidPacketAnchors packets{};

    // Diagnostics
    std::vector<std::string> errors;
    std::vector<std::string> notes;

    [[nodiscard]] bool hasCoreCameraHooks() const noexcept;
    [[nodiscard]] bool hasPacketHooks() const noexcept;
    [[nodiscard]] bool hasPacketReplayHooks() const noexcept;
    [[nodiscard]] bool hasPhase1PacketLayouts() const noexcept;
    [[nodiscard]] bool hasPhase2PacketLayouts() const noexcept;
    [[nodiscard]] bool hasWorldLaunchHooks() const noexcept;
    [[nodiscard]] bool hasWorldTimeHooks() const noexcept;
    [[nodiscard]] bool hasLevelSimPauseHooks() const noexcept;
    [[nodiscard]] bool hasLocalDimensionHooks() const noexcept;
    [[nodiscard]] bool hasDimensionTeleportHooks() const noexcept;
    [[nodiscard]] bool hasDimensionAckHooks() const noexcept;
    // Call on the server thread with a live level and player. Returns whether the request was dispatched.
    [[nodiscard]] bool requestPlayerChangeDimension(
        void*                level,
        void*                player,
        int32_t              fromDim,
        int32_t              toDim,
        std::array<float, 3> fromPos,
        std::array<float, 3> toPos
    ) const;
    [[nodiscard]] bool hasDimensionTransitionScreenHooks() const noexcept;
    [[nodiscard]] bool hasSeekFreezeHooks() const noexcept;
    [[nodiscard]] bool hasSceneStackHooks() const noexcept;
    [[nodiscard]] bool hasScreenPreviewHooks() const noexcept;
    [[nodiscard]] bool hasBlockRaycastHooks() const noexcept;
    [[nodiscard]] bool hasPersistentBlockHooks() const noexcept;
    [[nodiscard]] bool hasPersistentItemHooks() const noexcept;
    [[nodiscard]] bool hasActorEnumerationAnchors() const noexcept {
        return levelGetRuntimeActorListVa != 0 && levelRuntimeActorMgrOff >= 0 && levelRuntimeActorListOff >= 0
            && actorIsAliveSlot >= 0 && actorRemovedOff >= 0 && actorTryCreateAddActorPacketSlot >= 0;
    }
    [[nodiscard]] bool hasChunkSourceAnchors() const noexcept {
        return dimensionChunkSourceOff >= 0 && networkChunkSourceGetExistingChunkVa != 0
            && networkChunkSourceStorageOff >= 0;
    }
    [[nodiscard]] bool hasPendingChunkLoadsAnchors() const noexcept {
        return lcnhPendingChunksSizeOff >= 0 && lcnhDeferredCallbacksSizeOff >= 0;
    }
    [[nodiscard]] bool hasChunkDirtyAnchors() const noexcept {
        return levelChunkRecomputeHeightMapVa != 0 && levelRendererGetRenderChunkCoordinatorVa != 0
            && renderChunkCoordinatorSetDirtyVa != 0;
    }
    [[nodiscard]] bool hasSubChunkRequestAnchors() const noexcept {
        return clientLevelSubChunkManagerOff >= 0 && clientLevelOnSubChunkLoadedVa != 0;
    }
    [[nodiscard]] bool hasRegistryAnchors() const noexcept {
        return startGameBlockPropertiesOff >= 0 && digestServerBlockPropertiesVa != 0
            && cnhHandleItemRegistryPacketVa != 0 && itemRegistryApplyVa != 0;
    }
    [[nodiscard]] bool hasCustomBlockRegistrationAnchors() const noexcept {
        return blockPropertyStride > 0 && blockPropertyTagOff >= 0 && levelInitBlockDefsSlot >= 0
            && levelInitBlockDefsVa != 0 && levelInitFromDefsSlot >= 0 && levelInitFromDefsVa != 0
            && bdgBlockDefsListHeadOff >= 0 && blockDefNameOff >= 0 && bdgRegisterDataDrivenOneVa != 0
            && bdgInitFromDefOneVa != 0 && btrSingletonVa != 0 && btrForEachBlockTypeVa != 0
            && btrLookupByNameVa != 0 && btrFinalizeStorageVa != 0 && blockTypeCreatePermsVa != 0
            && blockTypeNameOff >= 0 && blockTypePermsOff >= 0 && levelGetBlockPaletteSlot >= 0
            && levelGetBlockPaletteVa != 0 && blockPaletteFromRuntimeIdOff >= 0;
    }
    [[nodiscard]] bool hasCustomBlockGeometryPreloadAnchors() const noexcept {
        return ciGetGeometryGroupSlot >= 0 && ciGetResourcePackMgrSlot >= 0 && rpmLoadSlot >= 0
            && ciGetGeometryGroupVa != 0 && ciGetResourcePackMgrVa != 0 && rpmLoadVa != 0
            && geometryLoadModelPackSyncVa != 0;
    }
    [[nodiscard]] bool hasCustomBlockVisualSynthesisAnchors() const noexcept {
        return rpmStackOff >= 0 && packInstanceStride > 0 && packInstancePackOff >= 0
            && packInstanceSubpackIdxOff >= 0 && packGetResourceVa != 0 && blockDefBaseComponentsOff >= 0
            && blockTypeComponentsOff >= 0 && blockComponentsOff >= 0 && bcsAllowModifyingOff >= 0
            && bcsAllowReplacementOff >= 0 && vtableBlockMatInstDesc != 0 && blockMatInstCtorVa != 0
            && blockTypeFinalizeVa != 0;
    }
    [[nodiscard]] bool hasIdleGuardAnchors() const noexcept {
        return oreUiRouterPushRouteVa != 0 && openPauseMenuVa != 0 && appPlatformGetFocusStateVa != 0
            && appFocusStateFocusedVal >= 0 && (vtableAppPlatform != 0 || vtableAppPlatformAndroid != 0);
    }
    [[nodiscard]] bool hasEcoModeAnchors() const noexcept {
        return ciGetOptionsSlot >= 0 && ciGetOptionsVa != 0 && optionsSetEcoModeVa != 0 && optionsGetEcoModeVa != 0
            && optionIdEcoMode > 0;
    }
    [[nodiscard]] bool hasDimensionProfileAnchors() const noexcept {
        return dimensionHeightRangeOff >= 0 && cnhHandleDimensionDataPacketVa != 0 && dimensionDefGroupLookupVa != 0;
    }
    [[nodiscard]] bool hasDimensionManagerAnchors() const noexcept {
        return levelDimensionMgrPtrOff >= 0 && levelDimensionMgrSubOff >= 0 && dimensionManagerRegisterVa != 0
            && dimensionManagerRegisterFactoryVa != 0 && dimensionDefGroupInsertVa != 0;
    }
    [[nodiscard]] bool hasPersistentNbtExtractAnchors() const noexcept {
        return levelBlockPaletteOff >= 0 && blockPaletteGetBlockVa != 0 && blockSerializationIdOff >= 0
            && (nbtIoWriteVa != 0 || compoundTagWriteVa != 0) && itemStackBaseSaveVa != 0;
    }
    [[nodiscard]] bool hasWeatherFogAnchors() const noexcept {
        return dimensionWeatherOff >= 0 && weatherFogLevelOff >= 0;
    }
    [[nodiscard]] bool hasFrameAlphaAnchors() const noexcept {
        return (screenContextSetFrameAlphaVa != 0 && screenContextGetFrameAlphaVa != 0)
            || (screenContextFrameAlphaOff >= 0 && screenContextFrameAlphaIdxOff >= -1);
    }
    [[nodiscard]] bool hasCameraRollAnchors() const noexcept {
        return lrpSetupCameraVa != 0 && matrixStackGetTopVa != 0;
    }
    [[nodiscard]] bool hasLrpCameraStateOffsets() const noexcept {
        return lrpCameraPosOff >= 0 && lrpCameraTargetPosOff >= 0 && lrpNegCameraTargetPosOff >= 0
            && lrpViewMatrixOff >= 0 && lrpCameraForwardOff >= 0 && lrpCameraUpOff >= 0;
    }
    [[nodiscard]] bool hasFirstPersonHandsAnchors() const noexcept {
        return inGamePlayScreenShouldRenderItemInHandVa != 0 && inGamePlayScreenRenderItemInHandVa != 0
            && inGamePlayScreenRenderItemInHandVa != inGamePlayScreenShouldRenderItemInHandVa;
    }
    [[nodiscard]] bool hasObserverSkinHudAnchors() const noexcept {
        return playerSkinOff >= 0 && playerUpdateSkinVa != 0 && playerSuppliesOff >= 0
            && playerInventorySelectedOff >= 0 && playerInventoryContainerOff >= 0 && inventoryGetItemSlot >= 0
            && inventorySetItemSlot >= 0 && playerGetGameTypeVa != 0;
    }
    [[nodiscard]] bool hasItemInUseComponentAnchors() const noexcept {
        return itemInUseTypeHash != 0 && itemInUsePayloadOff >= 0 && itemInUseStride > 0 && itemInUseItemOff >= 0
            && itemInUseDurationOff >= 0;
    }
    [[nodiscard]] bool hasAnimCompInvalidateAnchors() const noexcept {
        return actorGetAnimCompSlotOff >= 0 && animCompChildrenOff >= 0
            && animCompChildStride >= 16 && animCompChildPtrOff >= 0
            && animCompChildPtrOff + static_cast<int32_t>(sizeof(uintptr_t)) <= animCompChildStride
            && (animCompInvalidateVa != 0 || animCompStampOff >= 0);
    }
    [[nodiscard]] bool hasPlayerUseSyncAnchors() const noexcept {
        bool const hasIsUsing = playerIsUsingItemVa != 0
            || (itemStackIsNullVa != 0 && playerItemInUseOff >= 0);
        bool const hasSupplies = playerGetSuppliesVa != 0 || playerSuppliesOff >= 0;
        bool const hasSelected = playerInvGetSelectedItemVa != 0
            || (suppliesContainerOff >= 0 && suppliesSelectedSlotOff >= 0 && containerGetItemSlotOff >= 0);
        bool const hasMaxDur = itemStackGetMaxUseDurationVa != 0 || itemGetMaxUseDurationSlotOff >= 0;
        return hasIsUsing && hasSupplies && hasSelected && hasMaxDur
            && playerStartUsingItemVa != 0 && playerStopUsingItemVa != 0
            && entityGetStatusFlagVa != 0;
    }
    [[nodiscard]] bool hasSubChunkSerializeAnchor() const noexcept {
        return subChunkSerializeVa != 0
            || (subChunkBlocksOff >= 0 && subChunkAbsoluteIndexOff >= 0 && subChunkNetworkBlockWriteCbVa != 0);
    }
    [[nodiscard]] bool hasSubChunkPlaceHolderAnchor() const noexcept {
        return subChunkIsPlaceHolderVa != 0
            || (subChunkBlocksOff >= 0 && placeholderBlockLookupVa != 0 && placeholderBlockRegVa != 0
                && placeholderBlockNameVa != 0);
    }
    [[nodiscard]] bool hasLevelChunkGetSubChunkAnchor() const noexcept {
        return levelChunkGetSubChunkVa != 0 || (levelChunkSubChunksOff >= 0 && subChunkStride > 0);
    }
    [[nodiscard]] bool hasLevelChunkIsEmptyClientChunkAnchor() const noexcept {
        return levelChunkIsEmptyClientChunkOff >= 0x1000 && levelChunkIsEmptyClientChunkOff <= 0x2000;
    }
    [[nodiscard]] bool hasPopulateHeightMapAnchor() const noexcept {
        return levelChunkPopulateHeightMapVa != 0 || levelChunkHeightMapOff >= 0;
    }
    [[nodiscard]] const char* chunkSerializationError() const noexcept {
        if (!hasSubChunkSerializeAnchor()) return "subChunkSerialize unresolved";
        if (!hasSubChunkPlaceHolderAnchor()) return "subChunkIsPlaceHolder unresolved";
        if (!hasLevelChunkGetSubChunkAnchor()) return "levelChunkGetSubChunk unresolved";
        if (!levelChunkSerializeBiomesVa) return "levelChunkSerializeBiomes unresolved";
        if (!levelChunkSerializeBorderBlocksVa) return "levelChunkSerializeBorderBlocks unresolved";
        if (!levelChunkSerializeBlockEntitiesVa) return "levelChunkSerializeBlockEntities unresolved";
        if (!hasPopulateHeightMapAnchor()) return "levelChunkPopulateHeightMap unresolved";
        if (!vtableVarIntDataOutput) return "VarIntDataOutput vtable unresolved";
        return nullptr;
    }
    [[nodiscard]] bool        hasChunkSerializationAnchors() const noexcept { return !chunkSerializationError(); }
    [[nodiscard]] const char* worldSnapshotAnchorError() const noexcept {
        if (auto error = chunkSerializationError()) return error;
        if (!ciGetLocalPlayerVa) return "ciGetLocalPlayer unresolved";
        if (!ciGetLevelVa) return "ciGetLevel unresolved";
        if (!clientLevelGetDimensionVa) return "clientLevelGetDimension unresolved";
        if (!levelChunkSerializeSubChunkBlockEntitiesVa && levelChunkBlockEntitiesOff < 0)
            return "levelChunkSerializeSubChunkBlockEntities and levelChunkBlockEntitiesOff unresolved";
        if (!hasChunkSourceAnchors()) return "Chunk source anchors unresolved";
        if (!hasRegistryAnchors()) return "Registry capture anchors unresolved";
        if (!hasDimensionProfileAnchors()) return "Dimension profile anchors unresolved";
        if (!hasActorEnumerationAnchors()) return "Actor enumeration anchors unresolved";
        return nullptr;
    }
    [[nodiscard]] bool        hasItemRegistryScopeAnchors() const noexcept;
    [[nodiscard]] bool        hasExportFrameHooks() const noexcept;
    [[nodiscard]] bool        hasSolidSkyHooks() const noexcept;
    [[nodiscard]] bool        hasParticleClearHooks() const noexcept;
    [[nodiscard]] bool        hasRenderChunkHooks() const noexcept;
    [[nodiscard]] bool        hasFmodNrtHooks() const noexcept;
    [[nodiscard]] bool        hasFullFmodExportHooks() const noexcept;
    [[nodiscard]] bool        hasEntityRenderHooks() const noexcept;
    [[nodiscard]] bool        hasParticleRenderHooks() const noexcept;
    [[nodiscard]] bool        hasSubChunkDirectHooks() const noexcept;
    [[nodiscard]] bool        hasResourcePackRepoHooks() const noexcept;
    [[nodiscard]] bool        bgfxExportResizeReady() const noexcept;
    [[nodiscard]] bool        bgfxOffscreenExportReady() const noexcept;
    [[nodiscard]] bool        exportViewportReady() const noexcept;
    [[nodiscard]] std::string toJson() const;
    [[nodiscard]] std::string summaryString() const;
};

// How many real anchors (slots, offsets, function pointers, vtables, slot counts, sizes) are
// resolved for the current game version. Image metadata, flags, RTTI class names and
// diagnostics are not counted.
struct AnchorSummary {
    size_t                        total    = 0;
    size_t                        resolved = 0;
    std::vector<std::string_view> missing;
};

[[nodiscard]] AnchorSummary summarizeAnchors(AndroidGameAnchors const& anchors);

// The three immediates the weather and time resolvers read. Defined here, not in the anchor
// translation unit, so the Android unit-test binary (which does not link that unit) can feed them
// the instruction words copied out of libminecraftpe.so.
namespace arm64decode {

struct MemOp {
    uint8_t rt  = 0;
    uint8_t rn  = 0;
    int32_t off = 0;
};

// `bl` (not `b`). The target is the constructor VA the caller must use; a store inside the
// constructor is never a candidate.
[[nodiscard]] inline bool isBl(uint32_t word) noexcept { return (word & 0xFC000000u) == 0x94000000u; }

[[nodiscard]] inline std::optional<MemOp> strX(uint32_t word) noexcept {
    if ((word & 0xFFC00000u) != 0xF9000000u) return std::nullopt;
    return MemOp{
        static_cast<uint8_t>(word & 0x1Fu),
        static_cast<uint8_t>((word >> 5) & 0x1Fu),
        static_cast<int32_t>(((word >> 10) & 0xFFFu) * 8u),
    };
}

[[nodiscard]] inline std::optional<MemOp> ldrX(uint32_t word) noexcept {
    if ((word & 0xFFC00000u) != 0xF9400000u) return std::nullopt;
    return MemOp{
        static_cast<uint8_t>(word & 0x1Fu),
        static_cast<uint8_t>((word >> 5) & 0x1Fu),
        static_cast<int32_t>(((word >> 10) & 0xFFFu) * 8u),
    };
}

[[nodiscard]] inline std::optional<MemOp> strS(uint32_t word) noexcept {
    if ((word & 0xFFC00000u) != 0xBD000000u) return std::nullopt;
    return MemOp{
        static_cast<uint8_t>(word & 0x1Fu),
        static_cast<uint8_t>((word >> 5) & 0x1Fu),
        static_cast<int32_t>(((word >> 10) & 0xFFFu) * 4u),
    };
}

// The Dimension::mWeather immediate: the `str` that follows the `bl` to the Weather constructor.
// One instruction may sit between them (the 1.26.66.1 constructor reloads the field before writing
// it); anything further away belongs to a different call. nullopt when the window has no such pair.
[[nodiscard]] inline std::optional<int32_t> dimensionWeatherStore(uint32_t const* words, size_t count) noexcept {
    if (words == nullptr) return std::nullopt;
    for (size_t j = 0; j + 1u < count; ++j) {
        if (!isBl(words[j])) continue;
        size_t const end = std::min(count, j + 3u);
        for (size_t k = j + 1u; k < end; ++k) {
            if (isBl(words[k])) break;
            auto const store = strX(words[k]);
            if (store && store->off >= 0x40) return store->off;
        }
    }
    return std::nullopt;
}

// The time-manager immediate: `ldr x0,[x0,#imm]; ret`. nullopt for anything else.
[[nodiscard]] inline std::optional<int32_t> timeManagerLoad(uint32_t const* words, size_t count) noexcept {
    if (words == nullptr || count != 2u || words[1] != 0xD65F03C0u) return std::nullopt;
    auto const load = ldrX(words[0]);
    if (!load || load->rt != 0 || load->rn != 0) return std::nullopt;
    return load->off;
}

struct RegPair {
    uint8_t dst = 0;
    uint8_t src = 0;
};

// `fmov sD, sN` (single-precision register-to-register move).
[[nodiscard]] inline bool isFmovSReg(uint32_t word) noexcept { return (word & 0xFFFFFC00u) == 0x1E204000u; }

// `add x8, sp, #imm` (indirect sret buffer address setup).
[[nodiscard]] inline bool isAddX8SpImm(uint32_t word) noexcept { return (word & 0xFF8003FFu) == 0x910003E8u; }

// `blr Xn`.
[[nodiscard]] inline std::optional<uint8_t> blrReg(uint32_t word) noexcept {
    if ((word & 0xFFFFFC1Fu) != 0xD63F0000u) return std::nullopt;
    return static_cast<uint8_t>((word >> 5) & 0x1Fu);
}

// `mov Xd, Xm` (`orr Xd, xzr, Xm`).
[[nodiscard]] inline std::optional<RegPair> movXReg(uint32_t word) noexcept {
    if ((word & 0xFFE0FFE0u) != 0xAA0003E0u) return std::nullopt;
    return RegPair{static_cast<uint8_t>(word & 0x1Fu), static_cast<uint8_t>((word >> 16) & 0x1Fu)};
}

// ActorRenderDispatcher::extractRenderTextObjects callsite in a LevelRendererPlayer slot:
// a `bl` preceded within 16 instructions by `add x8, sp, #imm` (sret) and at least 6 single-precision
// `fmov sD, sN` register moves (8 float args). Returns the instruction index of the matching `bl`.
[[nodiscard]] inline std::optional<size_t>
extractRenderTextObjectsCallIndex(uint32_t const* words, size_t count, size_t startIdx = 0u) noexcept {
    if (words == nullptr || startIdx >= count) return std::nullopt;
    for (size_t i = startIdx; i < count; ++i) {
        if (!isBl(words[i])) continue;
        size_t const winStart  = (i > 16u) ? (i - 16u) : 0u;
        bool         hasSret   = false;
        size_t       fmovCount = 0u;
        for (size_t j = winStart; j < i; ++j) {
            if (isAddX8SpImm(words[j])) hasSret = true;
            if (isFmovSReg(words[j])) ++fmovCount;
        }
        if (hasSret && fmovCount >= 6u) {
            return i;
        }
    }
    return std::nullopt;
}

// First virtual call on saved `this` starting at `startIdx`:
// `ldr xV, [thisReg]; ... ldr xFn, [xV, #imm]; ... blr xFn` where `imm > 0`, `(imm % 8) == 0`,
// and `slot = imm / 8 < maxSlotExclusive`. Returns the vtable slot index.
[[nodiscard]] inline std::optional<int>
firstSelfVirtualCallSlot(uint32_t const* words, size_t count, size_t startIdx, size_t maxSlotExclusive) noexcept {
    constexpr uint32_t kRet = 0xD65F03C0u;
    if (words == nullptr || startIdx >= count || maxSlotExclusive == 0u) return std::nullopt;

    uint8_t      thisReg     = 0u;
    size_t const prologueEnd = std::min(count, size_t{24u});
    for (size_t j = 0u; j < prologueEnd; ++j) {
        if (isBl(words[j]) || blrReg(words[j]).has_value() || words[j] == kRet) break;
        if (auto const mv = movXReg(words[j]); mv && mv->src == 0u && mv->dst >= 19u && mv->dst <= 28u) {
            thisReg = mv->dst;
            break;
        }
    }

    for (size_t i = startIdx; i < count; ++i) {
        auto const blr = blrReg(words[i]);
        if (!blr) continue;
        uint8_t const fnReg     = *blr;
        size_t const  slotStart = (i > 6u) ? (i - 6u) : 0u;
        for (size_t k = i; k-- > slotStart;) {
            if (isBl(words[k]) || blrReg(words[k]).has_value() || words[k] == kRet) break;
            auto const slotLd = ldrX(words[k]);
            if (!slotLd || slotLd->rt != fnReg) continue;
            if (slotLd->off <= 0 || (slotLd->off % 8) != 0) break;
            size_t const slot = static_cast<size_t>(slotLd->off / 8);
            if (slot >= maxSlotExclusive) break;

            uint8_t const vtReg   = slotLd->rn;
            size_t const  vtStart = (k > 6u) ? (k - 6u) : 0u;
            for (size_t m = k; m-- > vtStart;) {
                if (isBl(words[m]) || blrReg(words[m]).has_value() || words[m] == kRet) break;
                auto const vtLd = ldrX(words[m]);
                if (!vtLd || vtLd->rt != vtReg) continue;
                if (vtLd->off != 0) break;

                bool isThisBase = (vtLd->rn == thisReg);
                if (!isThisBase && vtLd->rn == 0u && thisReg != 0u) {
                    size_t const mvStart = (m > 3u) ? (m - 3u) : 0u;
                    for (size_t p = m; p-- > mvStart;) {
                        if (auto const mv = movXReg(words[p]); mv && mv->dst == 0u && mv->src == thisReg) {
                            isThisBase = true;
                            break;
                        }
                    }
                }
                if (isThisBase) {
                    return static_cast<int>(slot);
                }
                break;
            }
            break;
        }
    }
    return std::nullopt;
}

// `add x1, sp, #imm` (stack-allocated ScreenContext/View argument setup in UIScene::render).
[[nodiscard]] inline bool isAddX1SpImm(uint32_t word) noexcept { return (word & 0xFFC003FFu) == 0x910003E1u; }

// `ldrb Wt, [Xn, #imm]`.
[[nodiscard]] inline std::optional<MemOp> ldrbUimm(uint32_t word) noexcept {
    if ((word & 0xFFC00000u) != 0x39400000u) return std::nullopt;
    return MemOp{
        static_cast<uint8_t>(word & 0x1Fu),
        static_cast<uint8_t>((word >> 5) & 0x1Fu),
        static_cast<int32_t>((word >> 10) & 0xFFFu),
    };
}

// `tbz Wt, #bit, label` (any bit 0..31). Returns Rt.
[[nodiscard]] inline std::optional<uint8_t> tbzWReg(uint32_t word) noexcept {
    if ((word & 0x7F000000u) != 0x36000000u) return std::nullopt;
    return static_cast<uint8_t>(word & 0x1Fu);
}

// `cbz Wt, label`. Returns Rt.
[[nodiscard]] inline std::optional<uint8_t> cbzWReg(uint32_t word) noexcept {
    if ((word & 0xFF000000u) != 0x34000000u) return std::nullopt;
    return static_cast<uint8_t>(word & 0x1Fu);
}

// ScreenView::render current-time offset extractor:
// Given a `bl` to steady_clock::now at `steadyClockBlIdx`, matches:
//   `ldr xT, [objReg, #off]` immediately at `steadyClockBlIdx - 2`
//   `str xT, [objReg, #(off - 8)]` immediately at `steadyClockBlIdx - 1`
// (with `objReg != 31` and `off >= 8`), followed within 20 instructions by `str x0, [objReg, #off]`.
[[nodiscard]] inline std::optional<int32_t>
screenViewCurrentTimeOffset(uint32_t const* words, size_t count, size_t steadyClockBlIdx) noexcept {
    if (words == nullptr || steadyClockBlIdx < 2u || steadyClockBlIdx >= count || !isBl(words[steadyClockBlIdx])) {
        return std::nullopt;
    }
    auto const ld = ldrX(words[steadyClockBlIdx - 2u]);
    auto const st = strX(words[steadyClockBlIdx - 1u]);
    if (!ld || !st || ld->rn == 31u || ld->off < 8) return std::nullopt;
    if (st->rt != ld->rt || st->rn != ld->rn || st->off != ld->off - 8) return std::nullopt;

    size_t const winEnd = std::min(count, steadyClockBlIdx + 21u);
    for (size_t k = steadyClockBlIdx + 1u; k < winEnd; ++k) {
        auto const stNow = strX(words[k]);
        if (stNow && stNow->rt == 0u && stNow->rn == ld->rn && stNow->off == ld->off) {
            return ld->off;
        }
    }
    return std::nullopt;
}

struct ParticleEngineTimeOffsets {
    int32_t initializedOff  = -1;
    int32_t lastTickTimeOff = -1;
};

// ParticleSystemEngine::tick offset extractor:
// Scans prologue (first 24 insns) for `mov xN, x0` (`thisReg`, callee-saved x19..x28),
// then within 8 instructions after `steadyClockBlIdx` matches:
//   `ldrb wA, [thisReg, #mInit]`
//   `tbz  wA, #bit, ...` or `cbz wA, ...`
//   `ldr  xB, [thisReg, #mLast]`
//   `str  x0, [thisReg, #mLast]`
[[nodiscard]] inline std::optional<ParticleEngineTimeOffsets>
particleEngineTimeOffsets(uint32_t const* words, size_t count, size_t steadyClockBlIdx) noexcept {
    constexpr uint32_t kRet = 0xD65F03C0u;
    if (words == nullptr || steadyClockBlIdx >= count || !isBl(words[steadyClockBlIdx])) return std::nullopt;

    uint8_t      thisReg     = 31u;
    size_t const prologueEnd = std::min(count, std::min(steadyClockBlIdx, size_t{24u}));
    for (size_t j = 0u; j < prologueEnd; ++j) {
        if (isBl(words[j]) || blrReg(words[j]).has_value() || words[j] == kRet) break;
        if (auto const mv = movXReg(words[j]); mv && mv->src == 0u && mv->dst >= 19u && mv->dst <= 28u) {
            thisReg = mv->dst;
            break;
        }
    }
    if (thisReg == 31u) return std::nullopt;

    size_t const winEnd = std::min(count, steadyClockBlIdx + 9u);
    for (size_t i = steadyClockBlIdx + 1u; i < winEnd; ++i) {
        auto const ldInit = ldrbUimm(words[i]);
        if (!ldInit || ldInit->rn != thisReg) continue;
        for (size_t j = i + 1u; j < winEnd; ++j) {
            auto const tbz = tbzWReg(words[j]);
            auto const cbz = cbzWReg(words[j]);
            if (tbz != ldInit->rt && cbz != ldInit->rt) continue;
            for (size_t k = j + 1u; k < winEnd; ++k) {
                auto const ldLast = ldrX(words[k]);
                if (!ldLast || ldLast->rn != thisReg) continue;
                for (size_t m = k + 1u; m < winEnd; ++m) {
                    auto const stLast = strX(words[m]);
                    if (stLast && stLast->rt == 0u && stLast->rn == thisReg && stLast->off == ldLast->off) {
                        return ParticleEngineTimeOffsets{ldInit->off, ldLast->off};
                    }
                }
            }
        }
    }
    return std::nullopt;
}

} // namespace arm64decode

[[nodiscard]] AndroidGameAnchors resolveAndroidGameAnchors();
void                             prefetchAndroidGameAnchorsAsync();
void                             cancelAndroidGameAnchorsPrefetch();
[[nodiscard]] AndroidGameAnchors
takeOrResolveAndroidGameAnchors(double* outMainWaitMs = nullptr, bool* outPrefetched = nullptr);
[[nodiscard]] AndroidGameAnchors const& cachedAndroidGameAnchors();

#ifdef PLAYBACK_OFFLINE_ELF_LOADER
[[nodiscard]] AndroidGameAnchors resolveAndroidGameAnchorsFromFile(std::string const& elfPath);
#endif

} // namespace playback::platform::android
