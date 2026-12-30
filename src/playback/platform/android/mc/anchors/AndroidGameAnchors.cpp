#include "playback/platform/android/runtime/AndroidGameAnchors.h"

#include "playback/platform/android/mc/anchors/AnchorReport.h"
#include "playback/platform/android/mc/anchors/ElfImage.h"
#include "playback/platform/android/mc/anchors/PacketAnchors.h"
#include "playback/platform/android/mc/anchors/ResolveInternal.h"
#include "playback/platform/android/mc/anchors/RuntimeImage.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#ifndef PLAYBACK_OFFLINE_ELF_LOADER
#include <sys/resource.h>
#endif

namespace playback::platform::android {

namespace {

using namespace playback::platform::android::anchors_detail;

[[nodiscard]] AndroidGameAnchors resolveFromRuntimeImage(RuntimeImage& img, bool emitLogs = true) {
    auto const         t0 = std::chrono::steady_clock::now();
    AndroidGameAnchors out;

    ResolveContext ctx(img, out);
    if (!resolveIndexAndPreCandidates(ctx)) {
        return out;
    }

    resolveCoreAnchors(ctx);
    resolveWorldAccessAnchors(ctx);
    resolveActorAndCameraAnchors(ctx);
    resolveNetworkAnchors(ctx);
    resolveActorWriteCompletionAnchors(ctx);
    resolveWorldLaunchAnchors(ctx);
    resolveUiAndOfflineTimeAnchors(ctx);
    resolveGraphicsAndRenderChunkAnchors(ctx);
    resolveFmodAnchors(ctx);
    resolveEntityRenderAnchors(ctx);
    for (auto const& [name, va] : std::array{
             std::pair{"particleEngineRenderVa", out.particleEngineRenderVa},
             std::pair{"particleSystemEngineRenderVa", out.particleSystemEngineRenderVa},
             std::pair{"particleEngineRenderCustomParticlesVa", out.particleEngineRenderCustomParticlesVa}
         }) {
        out.notes.emplace_back(std::string(name) + (va ? " RVA=" + std::to_string(va - img.loadBias) : " unresolved"));
    }
    resolveSubChunkAndLevelChunkAnchors(ctx);
    resolveResourcePackAnchors(ctx);
    resolveGlExportAnchors(ctx);
    anchors_detail::resolveAllPacketAnchors(img, out);

    out.majorLine = detectMajorLine(out);

    auto const t1 = std::chrono::steady_clock::now();
    out.resolveMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (emitLogs) {
        // AnchorReport counts raw fields: inline scalar frame alpha contributes three missing
        // entries (getter VA, setter VA and index offset) even when hasFrameAlphaAnchors() succeeds.
        logAnchorStats(out);
    }
    return out;
}

} // namespace

bool AndroidGameAnchors::hasCoreCameraHooks() const noexcept {
    return mcpeFound && vtableClientInstance != 0 && vtableLevel != 0 && vtableLocalPlayer != 0 && vtableActor != 0
        && vtableLevelRenderer != 0 && vtableLevelRendererPlayer != 0 && vtableOptions != 0 && ciUpdateSlot >= 0
        && ciGetLocalPlayerSlot >= 0 && ciGetLevelSlot >= 0 && ciGetOptionsSlot >= 0 && ciGetLevelRendererSlot >= 0
        && ciSetCameraEntitySlot >= 0 && ciGetCameraEntitySlot >= 0 && ciIsInGameSlot >= 0 && levelTickSlot >= 0
        && mcSetSimTimePauseSlot >= 0 && mcSetSimTimeScaleSlot >= 0 && mcSimTimerOff >= 0 && timerTimeScaleOff >= 0
        && actorGetPositionSlot >= 0 && actorStateVectorOff >= 0 && actorGetInterpolatedRotationSlot >= 0
        && actorRotationOff >= 0 && actorTeleportToSlot >= 0 && actorLerpMotionSlot >= 0
        && lrLevelRendererPlayerOff >= 0 && lrcCameraPosOff >= 0 && lrcCameraTargetPosOff >= 0
        && optionsSetPlayerViewPerspectiveSlot >= 0 && optionsGetPlayerViewPerspectiveSlot >= 0
        && lrpPreRenderUpdateSlot >= 0 && lrcRenderSlot >= 0;
}

bool AndroidGameAnchors::hasPacketHooks() const noexcept {
    return mcpeFound && vtableLoopbackPacketSender != 0 && vtableClientNetworkHandler != 0
        && vtableReadOnlyBinaryStream != 0 && vtableBinaryStream != 0 && loopbackSendSlot >= 0
        && loopbackSendToServerSlot >= 0 && packetGetIdSlot >= 0 && packetGetNameSlot >= 0
        && packetWriteWithModeSlot >= 0 && packetWriteSlot >= 0 && packetReadSlot >= 0 && packetReadImplSlot >= 0
        && packetHandlerOff >= 0 && dispatcherHandleSlot >= 0 && necMovePlayerSlot >= 0 && necLevelChunkSlot >= 0
        && necSetTimeSlot >= 0 && necStartGameSlot >= 0 && necAddActorSlot >= 0 && necAddPlayerSlot >= 0
        && mcPacketsCreatePacketVa != 0;
}

bool AndroidGameAnchors::hasPhase1PacketLayouts() const noexcept {
    return mcpeFound && hasPacketHooks() && packets.hasPhase1PacketLayouts();
}

bool AndroidGameAnchors::hasPhase2PacketLayouts() const noexcept {
    return mcpeFound && hasPacketHooks() && packets.hasPhase2PacketLayouts();
}

bool AndroidGameAnchors::hasPacketReplayHooks() const noexcept {
    return mcpeFound && mcPacketsCreatePacketVa != 0 && vtableClientNetworkHandler != 0 && vtableBinaryStream != 0
        && vtableReadOnlyBinaryStream != 0 && packetGetIdSlot >= 0 && packetWriteSlot >= 0 && packetReadSlot >= 0
        && packetHandlerOff >= 0 && dispatcherHandleSlot >= 0 && serverLevelSubTickVa != 0;
}

bool AndroidGameAnchors::hasWorldLaunchHooks() const noexcept {
    return mcpeFound && mscTickVa != 0 && mscScreenModelOff >= 0 && msmStartLocalServerAsyncVa != 0
        && levelSettingsDefaultCtorVa != 0 && levelSettingsDtorVa != 0 && ciRequestLeaveGameAsyncVa != 0
        && ciIsLeaveGameDoneVa != 0 && mgGetLevelListCacheVa != 0 && mgGetServerInstanceVa != 0 && mgIsInServerVa != 0
        && llcDeleteLevelSlot >= 0 && llcGetBasePathSlot >= 0 && packets.hasLevelSettingsLaunchLayout();
}

bool AndroidGameAnchors::hasWorldTimeHooks() const noexcept {
    return mcpeFound && levelSetTimeSlot >= 0 && levelSetTimeVa != 0 && levelSetTimeSlot < levelSlotCount
        && ciGetLevelSlot >= 0;
}

bool AndroidGameAnchors::hasLevelSimPauseHooks() const noexcept {
    return mcpeFound && ciGetLevelSlot >= 0 && levelSetSimPausedSlot >= 0 && levelSetSimPausedVa != 0
        && levelSetSimPausedSlot < levelSlotCount;
}

bool AndroidGameAnchors::hasLocalDimensionHooks() const noexcept {
    // The DimensionType getter is the reader. ciGetLocalPlayer is how the game thread reaches the
    // Actor pointer the getter consumes unchanged.
    return mcpeFound && ciGetLocalPlayerVa != 0 && dimensionTypeGetterVa != 0;
}

bool AndroidGameAnchors::hasDimensionTeleportHooks() const noexcept {
    return mcpeFound && vtableServerPlayer && serverLevelSubTickVa && serverLevelGetOrCreateDimensionSlot >= 0
        && serverLevelGetOrCreateDimensionVa && serverLevelGetPlayerByUuidSlot >= 0 && serverLevelGetPlayerByUuidVa
        && serverPlayerChangeDimensionSlot >= 0 && serverPlayerChangeDimensionVa
        && levelRequestPlayerChangeDimensionSlot >= 0 && levelRequestPlayerChangeDimensionVa
        && userEntityIdComponentStride > 0 && userEntityIdUuidOff >= 0 && ciGetLocalPlayerVa;
}

bool AndroidGameAnchors::hasDimensionAckHooks() const noexcept {
    return mcpeFound && ciGetLocalPlayerVa && dimensionWaitComponentStride > 0 && loopbackSendToServerVa
        && mcPacketsCreatePacketVa && packets.hasPlayerActionPacketLayout();
}

bool AndroidGameAnchors::requestPlayerChangeDimension(
    void*                level,
    void*                player,
    int32_t              fromDim,
    int32_t              toDim,
    std::array<float, 3> fromPos,
    std::array<float, 3> toPos
) const {
    if (!level || !player || !hasDimensionTeleportHooks()) return false;
    struct ChangeDimensionRequest {
        int32_t              state, fromDim, toDim;
        std::array<float, 3> fromPos, toPos;
        bool                 usePortal, respawn;
        uint16_t             reserved;
        uint64_t             agentTag;
    };
    static_assert(sizeof(ChangeDimensionRequest) == 48);
    ChangeDimensionRequest request{0, fromDim, toDim, fromPos, toPos, false, false, 0, 0};
    using RequestFn = void (*)(void*, void*, ChangeDimensionRequest*);
    reinterpret_cast<RequestFn>(levelRequestPlayerChangeDimensionVa)(level, player, &request);
    return true;
}

bool AndroidGameAnchors::hasDimensionTransitionScreenHooks() const noexcept {
    return mcpeFound && ciIsProgressScreenVa != 0 && ciIsWorldLoadingProgressScreenVa != 0;
}

bool AndroidGameAnchors::hasSeekFreezeHooks() const noexcept { return mcpeFound && mcUpdateGraphicsVa != 0; }

bool AndroidGameAnchors::hasSceneStackHooks() const noexcept {
    return mcpeFound && ciGetCurrentSceneStackVa && sceneStackGetTopScreenNameVa && sceneStackSchedulePopVa
        && sceneStackGetScheduledPopCountVa && sceneStackSchedulePopSlot >= 0
        && sceneStackGetScheduledPopCountSlot >= 0 && sceneStackIsOnSceneStackSlot >= 0
        && sceneStackIsOnSceneStackVa != 0;
}

bool AndroidGameAnchors::hasScreenPreviewHooks() const noexcept {
    // The offline verifier cannot include AndroidGameRuntime.h. Mirror its hook capacity here.
    constexpr auto kMaxContainerKeepOpenHooks = 32u;
    return hasSceneStackHooks() && !containerIsStillValidVas.empty()
        && containerIsStillValidVas.size() <= kMaxContainerKeepOpenHooks;
}

bool AndroidGameAnchors::hasBlockRaycastHooks() const noexcept {
    return mcpeFound && ciGetLocalPlayerVa && actorGetDimensionBlockSourceVa && vtableBlockSource
        && dimGetBlockSourceSlot >= 0 && dimGetBlockSourceVa && dimBlockSourceOff >= 0 && blockSourceClipParamsSlot >= 0
        && blockSourceClipSlot >= 0 && blockSourceClipVa && hitResultWeakRefReleaseVa;
}

bool AndroidGameAnchors::hasPersistentBlockHooks() const noexcept {
    return mcpeFound && ciGetLevelVa && clientLevelGetDimensionVa && hasChunkSourceAnchors()
        && levelChunkLoadStateOff >= 0 && levelChunkStateLoadedVal != 0 && dimensionHeightRangeOff >= 0
        && ciGetLocalPlayerVa && actorGetDimensionBlockSourceVa && vtableBlockSource
        && vtableStringByteInput && vtableCompoundTag && compoundTagDeletingDtorVa && nbtIoReadVa
        && blockSerializationIdOff >= 0 && vtableBinaryStream && vtableVarIntDataOutput
        && (compoundTagWriteVa || nbtIoWriteVa) && tryGetBlockFromNbtVa
        && blockSourceGetBlockSlot >= 0 && blockSourceGetBlockVa
        && blockSourceGetExtraBlockSlot >= 0 && blockSourceGetExtraBlockVa
        && blockSourceSetBlockSlot >= 0 && blockSourceSetBlockVa
        && blockSourceSetExtraBlockSlot >= 0 && blockSourceSetExtraBlockVa;
}

bool AndroidGameAnchors::hasItemRegistryScopeAnchors() const noexcept {
    return scopedItemRegistryCtorVa && scopedItemRegistryDtorVa && itemRegistryGetVa && weakPtrReleaseWeakVa;
}

bool AndroidGameAnchors::hasPersistentItemHooks() const noexcept {
    return mcpeFound && ciGetLevelVa && levelGetRuntimeEntitySlot >= 0 && levelGetRuntimeEntityVa && vtableActor
        && vtableStringByteInput && vtableCompoundTag && compoundTagDeletingDtorVa && nbtIoReadVa && vtableItemStack
        && vtableItemStackBase && itemStackDtorVa && itemStackBaseLoadVa && itemStackFromTagVa && actorSetArmorSlot >= 0
        && actorSetArmorVa && actorSetCarriedItemSlot >= 0 && actorSetCarriedItemVa && actorSetOffhandSlotSlot >= 0
        && actorSetOffhandSlotVa;
}

bool AndroidGameAnchors::hasExportFrameHooks() const noexcept {
    return mcpeFound && mgGameRendererOff >= 0 && gameRendererRenderCurrentFrameVa != 0
        && gameRendererLowFreqUIRenderOff >= 0 && ciSetThrottlingSlot >= 0
        && ciSetThrottlingVa != 0 && ciThrottlingEnabledOff >= 0 && ciThrottlingTickFreqOff >= 0
        && ciThrottlingRenderFreqOff >= 0;
}

bool AndroidGameAnchors::hasSolidSkyHooks() const noexcept {
    return mcpeFound && sceneClearPassCreateVa != 0 && sceneClearPassExecuteVa != 0
        && (sceneClearPassNameArgIndex == 1 || sceneClearPassNameArgIndex == 3 || sceneClearPassNameArgIndex == 4)
        && lrcRenderSkyVa != 0 && lrcRenderCloudsVa != 0 && lrpCameraUnderLiquidOff >= 0;
}

bool AndroidGameAnchors::hasParticleRenderHooks() const noexcept {
    return particleEngineRenderVa != 0 && particleSystemEngineRenderVa != 0;
}

bool AndroidGameAnchors::hasParticleClearHooks() const noexcept {
    return mcpeFound && vtableParticleEngine != 0 && particleEngineClearVa != 0 && lrParticleEngineOff >= 0
        && vtableParticleSystemEngine != 0 && particleSystemEngineClearVa != 0 && lrParticleSystemEngineOff >= 0;
}

bool AndroidGameAnchors::hasRenderChunkHooks() const noexcept {
    return mcpeFound && renderChunkClearMeshDataVa != 0 && renderChunkGeometryResetVa != 0
        && renderChunkEndRebuildVa != 0;
}

bool AndroidGameAnchors::hasFmodNrtHooks() const noexcept {
    return mcpeFound && vtableSoundSystemFMOD != 0 && ssfUpdateThunkSlot >= 0 && ssfUpdateThunkVa != 0
        && ssfFmodSystemOff >= 0 && ssfUpdateSlot >= 0 && ssfUpdateVa != 0 && ssfEnabledOff >= 0
        && ssfStreamPauseVa != 0;
}

bool AndroidGameAnchors::hasFullFmodExportHooks() const noexcept {
    return ssfUpdateVa && ssfUpdateThunkVa && ssfStreamPauseVa && ssfEnableVa && ssfSetOutputDeviceVa
        && ssfFmodSystemOff >= 0;
}

bool AndroidGameAnchors::hasEntityRenderHooks() const noexcept {
    return mcpeFound && actorRenderDispatcherRender6Va != 0 && actorRenderDispatcherRender3Va != 0
        && actorSpatialNetworkDataOff >= 0;
}

bool AndroidGameAnchors::hasSubChunkDirectHooks() const noexcept {
    return mcpeFound && subChunkStateOff >= 0 && subChunkResetLightsVa != 0
        && subChunkResetVa != 0 && subChunkSetBlocksToUniformVa != 0 && levelChunkDeserializeSubChunkVa != 0
        && levelChunkDeserializeBiomesVa != 0 && levelChunkDeserializeBorderBlocksVa != 0
        && levelChunkGetSubChunkVa != 0 && subChunkStride > 0;
}

bool AndroidGameAnchors::hasResourcePackRepoHooks() const noexcept {
    return mcpeFound && mgGetResourcePackRepoSlot >= 0 && mgGetResourcePackRepoVa != 0 && mgResourcePackRepoOff >= 0
        && ciGetResourcePackRepoSlot >= 0 && ciGetResourcePackRepoVa != 0 && vtableResourcePackRepository != 0
        && rprRefreshPacksSlot >= 0 && rprRefreshPacksVa != 0 && rprIsResourcePackLoadedSlot >= 0
        && rprIsResourcePackLoadedVa != 0 && rprAddWorldPackSourceSlot >= 0 && rprAddWorldPackSourceVa != 0
        && rprCurrentWorldPathOff >= 0 && rprAddWorldResourcePacksSlot >= 0 && rprAddWorldResourcePacksVa != 0
        && rprRemovePacksLoadedFromWorldSlot >= 0 && rprRemovePacksLoadedFromWorldVa != 0;
}

bool AndroidGameAnchors::exportViewportReady() const noexcept {
    return mcpeFound && mgSetRenderingSizeVa && mgSetRenderingSizeSlot >= 0 && mgSetUiSizeVa && mgSetUiSizeSlot >= 0
        && ciGetViewportInfoVa && ciSetViewportInfoVa && ciGetViewportInfoSlot >= 0
        && ciSetViewportInfoSlot == ciGetViewportInfoSlot + 1 && ciViewportInfoOff >= 0;
}

bool AndroidGameAnchors::bgfxOffscreenExportReady() const noexcept {
    return bgfxExportResizeReady() && bgfxRenderFrameFlagsOff >= 0 && bgfxGlUpdateResolutionVa && bgfxGlContextResizeVa
        && bgfxGlBackBufferFboOff >= 0 && bgfxGlMsaaBackBufferFboOff >= 0;
}

bool AndroidGameAnchors::bgfxExportResizeReady() const noexcept {
    return mcpeFound && bgfxGlSubmitVa != 0 && bgfxRenderFrameResolutionOff >= 0 && bgfxRenderFrameWidthOff >= 0
        && bgfxRenderFrameHeightOff >= 0;
}

namespace {

struct AnchorPrefetchState {
    std::mutex         mutex;
    std::thread        worker;
    bool               active = false;
    bool               ready  = false;
    AndroidGameAnchors result{};

    ~AnchorPrefetchState() {
        if (worker.joinable()) {
            worker.join();
        }
    }
};

AnchorPrefetchState& anchorPrefetchState() {
    static AnchorPrefetchState sState;
    return sState;
}

} // namespace

AndroidGameAnchors resolveAndroidGameAnchors() {
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
    RuntimeImage img;
    locateRuntimeImage(img);
    return resolveFromRuntimeImage(img);
#else
    AndroidGameAnchors out;
    out.errors.push_back(
        "resolveAndroidGameAnchors() requires Android runtime; use resolveAndroidGameAnchorsFromFile()"
    );
    return out;
#endif
}

void prefetchAndroidGameAnchorsAsync() {
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
    auto& state = anchorPrefetchState();
    {
        std::lock_guard lock(state.mutex);
        if (state.active || state.ready) {
            return;
        }
    }

    RuntimeImage img;
    locateRuntimeImage(img);
    if (!img.found) {
        return;
    }

    // Cap prefetch workers to avoid starving UI/render threads during Android startup.
    unsigned int const hw = std::thread::hardware_concurrency();
    img.maxWorkerThreads  = (hw > 4u) ? 2u : 1u;

    std::lock_guard lock(state.mutex);
    if (state.active || state.ready) {
        return;
    }
    if (state.worker.joinable()) {
        state.worker.join();
    }
    state.active = true;
    state.ready  = false;
    state.result = AndroidGameAnchors{};
    state.worker = std::thread([img = std::move(img)]() mutable {
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
        ::setpriority(PRIO_PROCESS, 0, 10);
#endif
        AndroidGameAnchors resolved = resolveFromRuntimeImage(img, /*emitLogs=*/false);
        auto&              st       = anchorPrefetchState();
        std::lock_guard    wlock(st.mutex);
        if (st.active) {
            st.result = std::move(resolved);
            st.ready  = true;
            st.active = false;
        }
    });
#endif
}

void cancelAndroidGameAnchorsPrefetch() {
    auto&       state = anchorPrefetchState();
    std::thread toJoin;
    {
        std::lock_guard lock(state.mutex);
        toJoin       = std::move(state.worker);
        state.active = false;
        state.ready  = false;
        state.result = AndroidGameAnchors{};
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
}

AndroidGameAnchors takeOrResolveAndroidGameAnchors(double* outMainWaitMs, bool* outPrefetched) {
    auto&              state = anchorPrefetchState();
    std::thread        toJoin;
    AndroidGameAnchors prefetchedResult;
    bool               hadPrefetch = false;

    auto const waitStart = std::chrono::steady_clock::now();
    {
        std::lock_guard lock(state.mutex);
        toJoin = std::move(state.worker);
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
    {
        std::lock_guard lock(state.mutex);
        if (state.ready) {
            prefetchedResult = std::move(state.result);
            hadPrefetch      = true;
        }
        state.active = false;
        state.ready  = false;
        state.result = AndroidGameAnchors{};
    }
    auto const waitEnd = std::chrono::steady_clock::now();

    if (hadPrefetch && prefetchedResult.mcpeFound) {
        logAnchorStats(prefetchedResult);
        if (outMainWaitMs) {
            *outMainWaitMs = std::chrono::duration<double, std::milli>(waitEnd - waitStart).count();
        }
        if (outPrefetched) {
            *outPrefetched = true;
        }
        return prefetchedResult;
    }

    auto const         syncStart  = std::chrono::steady_clock::now();
    AndroidGameAnchors syncResult = resolveAndroidGameAnchors();
    auto const         syncEnd    = std::chrono::steady_clock::now();
    if (outMainWaitMs) {
        *outMainWaitMs = std::chrono::duration<double, std::milli>(syncEnd - syncStart).count();
    }
    if (outPrefetched) {
        *outPrefetched = false;
    }
    return syncResult;
}

AndroidGameAnchors const& cachedAndroidGameAnchors() {
    static std::once_flag     once;
    static AndroidGameAnchors cached;
    std::call_once(once, []() { cached = resolveAndroidGameAnchors(); });
    return cached;
}

#ifdef PLAYBACK_OFFLINE_ELF_LOADER
AndroidGameAnchors resolveAndroidGameAnchorsFromFile(std::string const& elfPath) {
    MappedElfImage mapped;
    RuntimeImage   img;
    std::string    err;
    if (!loadOfflineElf64(elfPath, mapped, img, err)) {
        AndroidGameAnchors out;
        out.mcpePath = elfPath;
        out.errors.push_back(std::move(err));
        return out;
    }
    return resolveFromRuntimeImage(img);
}
#endif

} // namespace playback::platform::android
