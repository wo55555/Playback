#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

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
    uintptr_t   vtableDimension   = 0;
    uintptr_t   vtableLocalPlayer = 0;
    uintptr_t   vtablePlayer      = 0;
    uintptr_t   vtableActor       = 0;
    uintptr_t   vtableSceneStack  = 0;
    uintptr_t   vtableOptions     = 0;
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
    uintptr_t   vtableSoundSystemFMOD = 0;
    uintptr_t   vtablePacket          = 0;
    uintptr_t   vtableGuiData         = 0;

    // Primary vtable slot counts
    int ciSlotCount          = 0;
    int mgSlotCount          = 0;
    int mcSlotCount          = 0;
    int levelSlotCount       = 0;
    int serverLevelSlotCount = 0;
    int clientLevelSlotCount = 0;
    int dimensionSlotCount   = 0;
    int lpSlotCount          = 0;
    int playerSlotCount      = 0;
    int actorSlotCount       = 0;
    int sceneStackSlotCount  = 0;
    int optionsSlotCount     = 0;
    int lrSlotCount          = 0;
    int lrpSlotCount         = 0;
    int lrcSlotCount         = 0;
    int lpsSlotCount         = 0;
    int necSlotCount         = 0;
    int cnhSlotCount         = 0;
    int ssfSlotCount         = 0;

    // Core engine & lifecycle anchors
    int       ciUpdateSlot                  = -1;
    uintptr_t ciUpdateVa                    = 0;
    int       ciGetLocalPlayerSlot          = -1;
    uintptr_t ciGetLocalPlayerVa            = 0;
    int       ciGetMinecraftGameSlot        = -1;
    uintptr_t ciGetMinecraftGameVa          = 0;
    int32_t   ciMinecraftGameOff            = -1;
    int       ciGetLevelSlot                = -1;
    int       ciGetLevelConstSlot           = -1;
    uintptr_t ciGetLevelVa                  = 0;
    uintptr_t ciGetLevelConstVa             = 0;
    uintptr_t mcGetLevelVa                  = 0;
    int32_t   mcLevelOff                    = -1;
    int       ciIsLeaveGameDoneSlot         = -1;
    uintptr_t ciIsLeaveGameDoneVa           = 0;
    int       levelIsLeaveGameDoneSlot      = -1;
    int32_t   ciMinecraftOff                = -1;
    int       ciGetOptionsSlot              = -1;
    int       ciGetOptionsConstSlot         = -1;
    uintptr_t ciGetOptionsVa                = 0;
    uintptr_t ciGetOptionsConstVa           = 0;
    int32_t   ciOptionsOff                  = -1;
    int       ciGetLevelRendererSlot        = -1;
    uintptr_t ciGetLevelRendererVa          = 0;
    int32_t   ciLevelRendererOff            = -1;
    int       ciSetCameraEntitySlot         = -1;
    uintptr_t ciSetCameraEntityVa           = 0;
    int       ciGetCameraEntitySlot         = -1;
    uintptr_t ciGetCameraEntityVa           = 0;
    int32_t   ciCameraEntityOff             = -1;
    int       ciSetCameraTargetEntitySlot   = -1;
    uintptr_t ciSetCameraTargetEntityVa     = 0;
    int       ciGetCameraTargetEntitySlot   = -1;
    uintptr_t ciGetCameraTargetEntityVa     = 0;
    int32_t   ciCameraTargetEntityOff       = -1;
    int       ciIsInGameSlot                = -1;
    uintptr_t ciIsInGameVa                  = 0;
    int       ciIsShowingMenuSlot           = -1;
    uintptr_t ciIsShowingMenuVa             = 0;
    // CI thunks comparing the top screen to progress_screen / world_loading_progress_screen.
    int       ciIsProgressScreenSlot             = -1;
    uintptr_t ciIsProgressScreenVa               = 0;
    int       ciIsWorldLoadingProgressScreenSlot = -1;
    uintptr_t ciIsWorldLoadingProgressScreenVa   = 0;
    int       ciRequestLeaveGameSlot        = -1;
    uintptr_t ciRequestLeaveGameVa          = 0;
    int       ciRequestLeaveGameAsyncSlot   = -1;
    uintptr_t ciRequestLeaveGameAsyncVa     = 0;
    int       ciGetGuiDataSlot              = -1;
    uintptr_t ciGetGuiDataVa                = 0;
    int32_t   ciGuiDataOff                  = -1;
    int       ciOnGameEventNotificationSlot = -1;
    uintptr_t ciOnGameEventNotificationVa   = 0;
    // ClientInstance::onTick body. Secondary vtable (offset_to_top -0x60) slot 5 is a
    // `sub x0,x0,#0x60; b <body>` thunk; this is the branch target. Optional.
    uintptr_t clientInstanceOnTickVa = 0;

    uintptr_t mcUpdateVa             = 0;
    // MinecraftGame::updateGraphics, sole xref of "Minecraft Game - Frame update". Not a vtable
    // slot, and distinct from mcUpdateVa (Minecraft::update). Optional: a miss is a note.
    uintptr_t mcUpdateGraphicsVa = 0;
    // MinecraftGame::_update, vtable slot 3 and sole xref of "Main app outer update". Optional.
    uintptr_t mcOuterUpdateVa        = 0;
    int       mcSetSimTimePauseSlot  = -1;
    uintptr_t mcSetSimTimePauseVa    = 0;
    int       mcSetSimTimeScaleSlot  = -1;
    uintptr_t mcSetSimTimeScaleVa    = 0;
    int       mcGetSimPausedSlot     = -1;
    uintptr_t mcGetSimPausedVa       = 0;
    int32_t   mcSimTimerOff          = -1;
    bool      timerInlined           = false;
    uintptr_t timerGetTimeScaleVa    = 0;
    uintptr_t timerSetTimeScaleVa    = 0;
    // Timer::advanceTime, the client tick clock ClientInstance::update calls twice. Optional.
    uintptr_t timerAdvanceTimeVa     = 0;
    // SubChunk state at +0x18: `ldr w0,[x0,#0x18]; ret` then `str w1,[x0,#0x18]; ret`. Optional.
    uintptr_t subChunkStateGetVa     = 0;
    uintptr_t subChunkStateSetVa     = 0;
    int32_t   timerTimeScaleOff      = -1;
    int32_t   timerTicksPerSecondOff = -1;

    int       levelTickSlot          = -1;
    uintptr_t levelTickVa            = 0;
    // Level::setTime(int), self-discovered from LegacyClientNetworkHandler::handle(SetTimePacket).
    int       levelSetTimeSlot       = -1;
    uintptr_t levelSetTimeVa         = 0;
    int       serverLevelSubTickSlot = -1;
    uintptr_t serverLevelSubTickVa   = 0;
    uintptr_t clientLevelTickVa      = 0;

    int       sceneStackGetTopScreenNameSlot = -1;
    uintptr_t sceneStackGetTopScreenNameVa   = 0;

    // Camera & actor anchors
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
    int32_t   actorDimensionOff                = -1;
    int       dimensionGetIdSlot               = -1;
    uintptr_t dimensionGetIdVa                 = 0;
    int32_t   dimensionIdOff                   = -1;
    // int(Actor*) that reads DimensionTypeComponent. Self-discovered; 0 if unresolved.
    // x0 is the Actor pointer: registry at actor+0x10, entity id at actor+0x18. The body ends in
    // `ldr w0, [x8, x9, lsl #2]` (0xB8697900). Missing the component aborts, so the caller probes
    // the entt layout first and only invokes this for a component that is already present.
    uintptr_t dimensionTypeGetterVa            = 0;
    int       actorLerpMotionSlot              = -1;
    uintptr_t actorLerpMotionVa                = 0;
    uintptr_t actorSetPosVa                    = 0;
    uintptr_t actorSetPosImplVa                = 0;
    uintptr_t actorSetRotVa                    = 0;
    uintptr_t actorGetPosPrevVa                = 0;
    uintptr_t actorGetPosDeltaVa               = 0;

    int32_t   lrLevelRendererPlayerOff   = -1;
    uintptr_t lrGetLevelRendererPlayerVa = 0;
    int       lrcCameraPosUpdaterSlot    = -1;
    uintptr_t lrcCameraPosUpdaterVa      = 0;
    int32_t   lrcCameraPosOff            = -1;
    int32_t   lrcCameraTargetPosOff      = -1;
    int       lrpPreRenderUpdateSlot     = -1;
    uintptr_t lrpPreRenderUpdateVa       = 0;
    int       lrcRenderSlot              = -1;
    uintptr_t lrcRenderVa                = 0;
    uintptr_t lrpGetFovVa                = 0;
    uintptr_t lrpSetupCameraVa           = 0;
    uintptr_t lrRenderLevelVa            = 0;
    // ParticleSystemEngine::tick, the steady_clock stamp just after a now() stub. Optional.
    uintptr_t particleEngineTickVa = 0;
    // ItemInHandRenderer::tick, the first `bl` after the onTick body loads ItemInHandRenderer*
    // from the main vtable at +0x5C8. Optional.
    uintptr_t itemInHandRendererTickVa = 0;

    int       optionsSetPlayerViewPerspectiveSlot = -1;
    uintptr_t optionsSetPlayerViewPerspectiveVa   = 0;
    int       optionsGetPlayerViewPerspectiveSlot = -1;
    uintptr_t optionsGetPlayerViewPerspectiveVa   = 0;
    int32_t   optIdHideHud                        = -1;
    int       optionsGetHideHudSlot               = -1;
    uintptr_t optionsGetHideHudVa                 = 0;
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

    int     packetGetIdSlot           = -1;
    int     packetGetNameSlot         = -1;
    int     packetWriteWithModeSlot   = -1;
    int     packetWriteWithCtxSlot    = -1;
    int     packetWriteSlot           = -1;
    int     packetReadWithCtxSlot     = -1;
    int     packetReadWithCtxImplSlot = -1;
    int     packetReadSlot            = -1;
    int     packetReadImplSlot        = -1;
    int32_t packetHandlerOff          = -1;
    int     dispatcherHandleSlot      = 2;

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
    uintptr_t uiPropertyBagSetBoolVa   = 0;
    uintptr_t uiPropertyBagSetStringVa = 0;
    int       msmLeaveScreenSlot       = -1;
    uintptr_t msmLeaveScreenVa         = 0;

    // Diagnostics
    std::vector<std::string> errors;
    std::vector<std::string> notes;

    [[nodiscard]] bool        hasCoreCameraHooks() const noexcept;
    [[nodiscard]] bool        hasPacketHooks() const noexcept;
    [[nodiscard]] bool        hasPacketReplayHooks() const noexcept;
    [[nodiscard]] bool        hasWorldLaunchHooks() const noexcept;
    [[nodiscard]] bool        hasWorldTimeHooks() const noexcept;
    [[nodiscard]] bool        hasLocalDimensionHooks() const noexcept;
    [[nodiscard]] bool        hasDimensionTransitionScreenHooks() const noexcept;
    [[nodiscard]] std::string toJson() const;
    [[nodiscard]] std::string summaryString() const;
};

// How many real anchors (slots, offsets, function pointers, vtables, slot counts, sizes) are
// resolved for the current game version. Image metadata, flags, RTTI class names, diagnostics
// and the hardcoded dispatcherHandleSlot are not counted.
struct AnchorSummary {
    size_t                        total    = 0;
    size_t                        resolved = 0;
    std::vector<std::string_view> missing;
};

[[nodiscard]] AnchorSummary summarizeAnchors(AndroidGameAnchors const& anchors);

[[nodiscard]] AndroidGameAnchors        resolveAndroidGameAnchors();
[[nodiscard]] AndroidGameAnchors const& cachedAndroidGameAnchors();

#ifdef PLAYBACK_OFFLINE_ELF_LOADER
[[nodiscard]] AndroidGameAnchors resolveAndroidGameAnchorsFromFile(std::string const& elfPath);
#endif

} // namespace playback::platform::android
