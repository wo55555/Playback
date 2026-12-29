#include "playback/platform/android/mc/ClientInternal.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/replay/OfflineTickGate.h"
#include "playback/core/replay/PreviewFramePolicy.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/state/EditorContext.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

namespace playback::platform::android {

using namespace detail;

void AndroidGameRuntime::bgfxGlContextResizeDetour(void* glctx, uint32_t w, uint32_t h, uint32_t flags) {
    AndroidGameRuntime::instance().onBgfxGlContextResize(glctx, w, h, flags);
}

void AndroidGameRuntime::onBgfxGlContextResize(void* glctx, uint32_t w, uint32_t h, uint32_t flags) {
    DetourDepthGuard depthGuard(mActiveDetours);
    if (mSuppressGlContextResize.load(std::memory_order_acquire)) return;
    auto const orig = reinterpret_cast<BgfxGlContextResizeFn>(loadOrigPtr(mOrigBgfxGlContextResize));
    if (orig) orig(glctx, w, h, flags);
}

bool AndroidGameRuntime::isExportRenderSizeActive() const noexcept {
    return mExportRenderWidth.load(std::memory_order_acquire) > 0u
        && mExportRenderHeight.load(std::memory_order_acquire) > 0u;
}

bool AndroidGameRuntime::hasPendingExportViewportRestore() const noexcept {
    return mExportViewportSaved.load(std::memory_order_acquire);
}

void AndroidGameRuntime::bgfxGlSubmitDetour(void* self, void* renderFrame, void* clearQuad, void* textBlitter) {
    AndroidGameRuntime::instance().onBgfxGlSubmit(self, renderFrame, clearQuad, textBlitter);
}

void AndroidGameRuntime::onBgfxGlSubmit(void* self, void* renderFrame, void* clearQuad, void* textBlitter) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<BgfxGlSubmitFn>(loadOrigPtr(mOrigBgfxGlSubmit));
    if (!orig) {
        return;
    }

    uint32_t const targetW = mExportRenderWidth.load(std::memory_order_acquire);
    uint32_t const targetH = mExportRenderHeight.load(std::memory_order_acquire);
    if (targetW == 0 || targetH == 0) {
        if (mExportFboReleasePending.exchange(false, std::memory_order_acq_rel)) {
            AndroidEglOverlay::instance().releaseExportOffscreenFbo();
        }
        orig(self, renderFrame, clearQuad, textBlitter);
        if (mExportRestoreSuppressFrames.load(std::memory_order_acquire) > 0) {
            std::lock_guard lock(mBgfxResizeMutex);
            if (mExportRestoreSuppressFrames.load(std::memory_order_relaxed) > 0
                && mExportRestoreSuppressFrames.fetch_sub(1, std::memory_order_acq_rel) == 1
                && mExportRenderWidth.load(std::memory_order_acquire) == 0) {
                mSuppressGlContextResize.store(false, std::memory_order_release);
            }
        }
        return;
    }
    auto const& a = mDetourAnchors;
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(self) || !isSanePtr(renderFrame)
        || !a.bgfxOffscreenExportReady()) {
        orig(self, renderFrame, clearQuad, textBlitter);
        return;
    }

    auto& overlay    = AndroidEglOverlay::instance();
    auto  exportPass = overlay.beginExportOffscreenPass(static_cast<int>(targetW), static_cast<int>(targetH));
    if (!exportPass) {
        if (!mExportFboWarned.exchange(true, std::memory_order_relaxed)) {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: offscreen target unavailable for {}x{}",
                targetW,
                targetH
            );
        }
        orig(self, renderFrame, clearQuad, textBlitter);
        return;
    }

    uint32_t const fbo        = exportPass.fbo();
    int32_t const  resBase    = a.bgfxRenderFrameResolutionOff;
    int32_t const  widthOff   = resBase + a.bgfxRenderFrameWidthOff;
    int32_t const  heightOff  = resBase + a.bgfxRenderFrameHeightOff;
    int32_t const  flagsOff   = resBase + a.bgfxRenderFrameFlagsOff;
    uint32_t const savedW     = readField<uint32_t>(renderFrame, widthOff);
    uint32_t const savedH     = readField<uint32_t>(renderFrame, heightOff);
    uint32_t const savedFlags = readField<uint32_t>(renderFrame, flagsOff);
    uint32_t const savedBack  = readField<uint32_t>(self, a.bgfxGlBackBufferFboOff);
    uint32_t const savedMsaa  = readField<uint32_t>(self, a.bgfxGlMsaaBackBufferFboOff);
    uint32_t const prevW      = mLastExportSubmitFrameW.exchange(savedW, std::memory_order_relaxed);
    uint32_t const prevH      = mLastExportSubmitFrameH.exchange(savedH, std::memory_order_relaxed);
    if (savedW != prevW || savedH != prevH) {
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: export submit frameRes={}x{} target={}x{} fbo={}",
            savedW,
            savedH,
            targetW,
            targetH,
            fbo
        );
    }

    // Equal back buffers and disabled multisampling prevent a resolve to the native surface.
    writeField(renderFrame, widthOff, targetW);
    writeField(renderFrame, heightOff, targetH);
    writeField(renderFrame, flagsOff, savedFlags & ~0x70u);
    writeField(self, a.bgfxGlBackBufferFboOff, fbo);
    writeField(self, a.bgfxGlMsaaBackBufferFboOff, fbo);
    orig(self, renderFrame, clearQuad, textBlitter);
    writeField(renderFrame, widthOff, savedW);
    writeField(renderFrame, heightOff, savedH);
    writeField(renderFrame, flagsOff, savedFlags);
    writeField(self, a.bgfxGlBackBufferFboOff, savedBack);
    writeField(self, a.bgfxGlMsaaBackBufferFboOff, savedMsaa);
    exportPass.presentToDefault();
}

// Seek freeze

bool AndroidGameRuntime::hasSeekFreezeHooks() const noexcept {
    return !mStopping.load() && mDetourAnchors.hasSeekFreezeHooks();
}

bool AndroidGameRuntime::isSeekFreezeHooked() const noexcept {
    return mSeekFreezeHookEnabled.load() && mMcUpdateGraphicsHooked.load();
}

bool AndroidGameRuntime::isSeekDisplayFrozen() const noexcept {
    return isSeekFreezeHooked() && mSeekFreezeController.isDisplayFrozen();
}

void AndroidGameRuntime::setSeekFreezeInputProvider(SeekFreezeInputProvider provider) {
    std::lock_guard lock(mSeekFreezeMutex);
    mSeekFreezeInputProvider = std::move(provider);
}

bool AndroidGameRuntime::setSeekFreezeEnabled(bool enable) {
    std::lock_guard lock(mExportClockMutex);
    if (enable && !hasSeekFreezeHooks()) return false;
    mSeekFreezeHookEnabled.store(enable);
    bool const ok = syncMcUpdateGraphicsHookLocked() && (!enable || isSeekFreezeHooked());
    if (!enable || !ok) {
        mSeekFreezeHookEnabled.store(false);
        std::lock_guard freezeLock(mSeekFreezeMutex);
        mSeekFreezeController.reset();
    }
    return ok;
}

bool AndroidGameRuntime::syncMcUpdateGraphicsHookLocked() {
    if (mStopping.load() || (!mSeekFreezeHookEnabled.load() && !mExportClockHooked.load())) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) mHookOwner->mcUpdateGraphicsHook.reset();
#endif
        mMcUpdateGraphicsHooked.store(false);
        return true;
    }
    if (mMcUpdateGraphicsHooked.load()) return true;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    std::lock_guard lifecycleLock(mLifecycleMutex);
    return mInitialized && mHookOwner && !mStopping.load()
        && installDetour(
               mDetourAnchors.mcUpdateGraphicsVa,
               mDetourAnchors,
               hookEntry<&mcUpdateGraphicsDetour>(),
               mOrigMcUpdateGraphics,
               mHookOwner->mcUpdateGraphicsHook,
               mMcUpdateGraphicsHooked,
               "MinecraftGame::updateGraphics"
        );
#else
    return false;
#endif
}

// Export clock, offline ticks and throttling

bool AndroidGameRuntime::setExportClockHooksEnabled(bool enable) {
    if (!enable) {
        endOfflineTickGate();
        std::lock_guard lock(mExportClockMutex);
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) {
            mHookOwner->timerAdvanceTimeHook.reset();
        }
#endif
        mTimerAdvanceTimeHooked.store(false, std::memory_order_release);
        mExportClockHooked.store(false, std::memory_order_release);
        return syncMcUpdateGraphicsHookLocked();
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard lock(mExportClockMutex);
    if (isExportClockHooksInstalled()) {
        return true;
    }

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    AndroidGameAnchors anchorsCopy;
    bool               initialized = false;
    {
        std::lock_guard lifecycleLock(mLifecycleMutex);
        initialized = mInitialized;
        anchorsCopy = mDetourAnchors;
    }
    if (!initialized || mStopping.load(std::memory_order_acquire) || !mHookOwner) {
        return false;
    }

    auto rollback = [&]() {
        mHookOwner->timerAdvanceTimeHook.reset();
        mTimerAdvanceTimeHooked.store(false, std::memory_order_release);
        mExportClockHooked.store(false, std::memory_order_release);
        (void)syncMcUpdateGraphicsHookLocked();
    };

    bool const timerOk = mTimerAdvanceTimeHooked.load(std::memory_order_acquire)
                      || installDetour(
                             anchorsCopy.timerAdvanceTimeVa,
                             anchorsCopy,
                             hookEntry<&timerAdvanceTimeDetour>(),
                             mOrigTimerAdvanceTime,
                             mHookOwner->timerAdvanceTimeHook,
                             mTimerAdvanceTimeHooked,
                             "Timer::advanceTime"
                      );
    bool const onTickOk      = mClientInstanceOnTickHooked.load(std::memory_order_acquire);
    bool const renderFrameOk = mGameRendererRenderCurrentFrameHooked.load(std::memory_order_acquire)
                            || installDetour(
                                   anchorsCopy.gameRendererRenderCurrentFrameVa,
                                   anchorsCopy,
                                   hookEntry<&gameRendererRenderCurrentFrameDetour>(),
                                   mOrigGameRendererRenderCurrentFrame,
                                   mHookOwner->gameRendererRenderCurrentFrameHook,
                                   mGameRendererRenderCurrentFrameHooked,
                                   "GameRenderer::renderCurrentFrame"
                            );

    presentationHooks.frame = renderFrameOk;
    mExportClockHooked.store(timerOk && onTickOk && renderFrameOk, std::memory_order_release);
    bool const mgOk = syncMcUpdateGraphicsHookLocked() && mMcUpdateGraphicsHooked.load();
    if (mgOk && mExportClockHooked.load()) {
        playback::log::info(game::activeContext(), "AndroidGameRuntime: installed export clock/frame hooks");
        return true;
    }

    playback::log::warn(
        game::activeContext(),
        "AndroidGameRuntime: export clock hooks incomplete (updateGraphics={}, advanceTime={}, onTick={}, "
        "renderCurrentFrame={}); rolling back",
        mgOk,
        timerOk,
        onTickOk,
        renderFrameOk
    );
    rollback();
    return false;
#else
    playback::log::warn(
        game::activeContext(),
        "AndroidGameRuntime: export clock hooks unavailable without preloader hook backend"
    );
    return false;
#endif
}

bool AndroidGameRuntime::isOfflineRenderClockAvailable() const noexcept {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    std::lock_guard lifecycleLock(mLifecycleMutex);
    if (!mInitialized || mStopping.load(std::memory_order_acquire) || !mHookOwner) {
        return false;
    }
    if (isExportClockHooksInstalled()) {
        return true;
    }

    auto const& anchors = mDetourAnchors;
    return isCodePtrInImage(anchors.timerAdvanceTimeVa, anchors)
        && isCodePtrInImage(anchors.clientInstanceOnTickVa, anchors)
        && isCodePtrInImage(anchors.gameRendererRenderCurrentFrameVa, anchors)
        && isCodePtrInImage(anchors.mcUpdateGraphicsVa, anchors);
#else
    return false;
#endif
}

bool AndroidGameRuntime::isExportClockHooksInstalled() const noexcept {
    return mExportClockHooked.load(std::memory_order_acquire)
        && mMcUpdateGraphicsHooked.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::beginOfflineTickGate() {
    if (!isExportClockHooksInstalled()) {
        return false;
    }
    std::lock_guard lock(mOfflineTickGateMutex);
    if (!isExportClockHooksInstalled()) {
        return false;
    }
    mOfflineTickGrantActive.store(false, std::memory_order_release);
    mOfflineTickGrantConsumed.store(false, std::memory_order_release);
    return mOfflineTickGate.begin();
}

void AndroidGameRuntime::endOfflineTickGate() {
    {
        std::lock_guard lock(mOfflineTickGateMutex);
        mOfflineTickGate.end();
    }
    endOfflineReplayTickGrant();
}

core::runtime::OfflineReplayTickRequestResult
AndroidGameRuntime::requestOfflineReplayTick(core::runtime::OfflineReplayTickToken& token) {
    token = {};
    if (!isExportClockHooksInstalled()) {
        return core::runtime::OfflineReplayTickRequestResult::Unavailable;
    }
    std::lock_guard lock(mOfflineTickGateMutex);
    if (!isExportClockHooksInstalled()) {
        return core::runtime::OfflineReplayTickRequestResult::Unavailable;
    }
    return mOfflineTickGate.request(token);
}

bool AndroidGameRuntime::wasOfflineReplayTickCompleted(core::runtime::OfflineReplayTickToken token) const {
    std::lock_guard lock(mOfflineTickGateMutex);
    return mOfflineTickGate.wasCompleted(token);
}

std::optional<core::runtime::OfflineReplayTickCompletion>
AndroidGameRuntime::getOfflineReplayTickCompletion(core::runtime::OfflineReplayTickToken token) const {
    std::lock_guard lock(mOfflineTickGateMutex);
    return mOfflineTickGate.completion(token);
}

core::runtime::OfflineReplayTickPacing AndroidGameRuntime::takeOfflineReplayTickPacing() {
    std::lock_guard lock(mOfflineTickGateMutex);
    return mOfflineTickGate.takePacing();
}

void AndroidGameRuntime::setAppliedReplayTickProvider(std::function<int()> provider) {
    std::lock_guard lock(mAppliedReplayTickProviderMutex);
    mAppliedReplayTickProvider = std::move(provider);
}

void AndroidGameRuntime::grantPendingOfflineReplayTick() {
    bool hasPending = false;
    if (isExportClockHooksInstalled()) {
        auto& c = game::activeContext();
        std::scoped_lock lock(mOfflineTickGateMutex, c.mutex);
        hasPending = mOfflineTickGate.hasPending() || (mOfflineTickGate.isActive() && c.simulation.gateClientTicks
            && c.simulation.grantTick && !c.claimedGrant);
    }
    if (hasPending) {
        mOfflineTickGrantConsumed.store(false, std::memory_order_release);
        mOfflineTickGrantActive.store(true, std::memory_order_release);
    } else {
        mOfflineTickGrantActive.store(false, std::memory_order_release);
    }
}

void AndroidGameRuntime::endOfflineReplayTickGrant() {
    mOfflineTickGrantActive.store(false, std::memory_order_release);
    mOfflineTickGrantConsumed.store(false, std::memory_order_release);
}

void AndroidGameRuntime::setExportThrottlingDisabled(bool disable) {
    {
        std::lock_guard lock(mExportThrottleMutex);
        if (disable && (mExportThrottleClosing || mStopping.load(std::memory_order_acquire))) return;
        mExportThrottleRequested = disable;
    }
    if (isOnGameThread()) applyExportThrottling(mClientInstance.load(std::memory_order_acquire));
}

void AndroidGameRuntime::applyExportThrottling(void* ci) {
    std::lock_guard lock(mExportThrottleMutex);
    bool const      disable = mExportThrottleRequested;
    if (disable == mSavedExportThrottling.saved || !isSanePtr(ci)) return;
    AndroidGameAnchors const& a = mDetourAnchors;

    void* gr = mGameRenderer.load(std::memory_order_acquire);
    if (!isSanePtr(gr) && a.mgGameRendererOff >= 0) {
        if (void* const mg = getMinecraftGamePtr(ci, a); isSanePtr(mg)) {
            gr = readField<void*>(mg, a.mgGameRendererOff);
            if (isSanePtr(gr)) {
                mGameRenderer.store(gr, std::memory_order_release);
            }
        }
    }

    bool const canGr = isSanePtr(gr) && a.gameRendererLowFreqUIRenderOff >= 0;
    auto const setLowFreqUI = [&](uint8_t value, uint8_t* previous) {
        if (!canGr) return false;
        if (isCodePtrInImage(a.gameRendererSetLowFreqUIRenderVa, a)) {
            if (previous) *previous = readField<uint8_t>(gr, a.gameRendererLowFreqUIRenderOff);
            reinterpret_cast<GameRendererSetLowFreqUIRenderFn>(mc::stripTag(a.gameRendererSetLowFreqUIRenderVa))(
                gr,
                value != 0
            );
        } else {
            auto* const field = reinterpret_cast<std::byte*>(gr) + a.gameRendererLowFreqUIRenderOff;
            uint8_t current{};
            if (!readProcessMemory(mc::stripTag(field), sizeof(current), &current)) return false;
            if (previous) *previous = current;
            *field = std::byte{value};
        }
        return true;
    };

    if (disable) {
        bool const canCi = isCodePtrInImage(a.ciSetThrottlingVa, a) && a.ciThrottlingEnabledOff >= 0
                        && a.ciThrottlingTickFreqOff >= 0 && a.ciThrottlingRenderFreqOff >= 0;
        if (!canCi && !canGr) {
            return;
        }

        SavedExportThrottling saved{};
        if (canCi) {
            saved.ciSaved      = true;
            saved.ciEnabled    = readField<uint8_t>(ci, a.ciThrottlingEnabledOff);
            saved.ciTickFreq   = readField<int32_t>(ci, a.ciThrottlingTickFreqOff);
            saved.ciRenderFreq = readField<float>(ci, a.ciThrottlingRenderFreqOff);
            reinterpret_cast<CiSetThrottlingFn>(mc::stripTag(a.ciSetThrottlingVa))(ci, false, 0, 0.0f);
        }
        saved.grSaved = setLowFreqUI(0, &saved.grLowFreqUI);
        if (saved.grSaved) saved.grPtr = gr;
        saved.saved   = saved.ciSaved || saved.grSaved;
        mSavedExportThrottling = saved;
        return;
    }

    auto& saved = mSavedExportThrottling;
    if (saved.ciSaved && isCodePtrInImage(a.ciSetThrottlingVa, a)) {
        reinterpret_cast<CiSetThrottlingFn>(mc::stripTag(a.ciSetThrottlingVa))(
            ci,
            saved.ciEnabled != 0,
            saved.ciTickFreq,
            saved.ciRenderFreq
        );
        saved.ciSaved = false;
    }
    if (saved.grSaved && canGr && (gr != saved.grPtr || setLowFreqUI(saved.grLowFreqUI, nullptr))) {
        saved.grSaved = false;
        saved.grPtr   = nullptr;
    }
    saved.saved = saved.ciSaved || saved.grSaved;
}

void AndroidGameRuntime::onMcUpdateGraphics(void* mg, void const* ci, void const* timer) {
    DetourDepthGuard depthGuard(mActiveDetours);
    DetourDepthGuard graphicsDepthGuard(mUpdateGraphicsDepth);

    if (!mStopping.load(std::memory_order_acquire) && isSanePtr(mg)) {
        int32_t const grOff = mDetourAnchors.mgGameRendererOff;
        if (grOff >= 0) {
            void* const gr = readField<void*>(mg, grOff);
            if (isSanePtr(gr)) {
                mGameRenderer.store(gr, std::memory_order_release);
            }
        }
    }

    auto orig = reinterpret_cast<McUpdateGraphicsFn>(loadOrigPtr(mOrigMcUpdateGraphics));
    if (isSeekFreezeHooked() && !mStopping.load()) {
        SeekFreezeInputProvider provider;
        {
            std::lock_guard lock(mSeekFreezeMutex);
            provider = mSeekFreezeInputProvider;
        }
        auto const                         inputs = provider ? provider() : core::replay::SeekFreezeInputs{};
        core::replay::SeekFreezeStepResult step;
        {
            std::lock_guard lock(mSeekFreezeMutex);
            if (mSeekFreezeHookEnabled.load() && !mStopping.load()) {
                step = mSeekFreezeController.evaluateGraphicsUpdate(inputs, std::chrono::steady_clock::now());
            }
        }
        if (step.beganFreeze) playback::log::info(game::activeContext(), "AndroidGameRuntime: seek freeze begin");
        if (step.endedFreeze) {
            auto const& end = *step.endedFreeze;
            playback::log::info(
                game::activeContext(),
                "AndroidGameRuntime: seek freeze end reason={} skipped={} duration={}ms",
                core::replay::seekFreezeEndReasonName(end.reason),
                end.skippedFrames,
                end.durationMs
            );
            if (end.reason == core::replay::SeekFreezeEndReason::Timeout) {
                playback::log::warn(
                    game::activeContext(),
                    "AndroidGameRuntime: seek freeze timeout; resuming graphics"
                );
            }
        }
        if (step.skipGraphicsUpdate) {
            // Hooks real MinecraftGame::updateGraphics ("Update Graphics"), which runs after
            // MinecraftGame::_update destroys ScopedItemRegistry (draining packets here triggers
            // the 0xdeadc0de TLS trap in Packet::_read). After skipping rendering, the next frame's
            // MinecraftGame::_update -> onClientInstanceUpdate drains mGameTasks safely.
            return;
        }
    }
    if (orig) {
        orig(mg, ci, timer);
        mSeekFreezeController.noteGraphicsUpdatePresented();
    }
}

namespace {
struct ScopedFramePartial {
    explicit ScopedFramePartial(float value) : previous(presentationHooks.partialTick.exchange(value)) {}
    ~ScopedFramePartial() { presentationHooks.partialTick.store(previous); }
    float const previous;
};

keyframe::CameraTimelineRenderContextHandle previewFrame(
    core::replay::PreviewFrameSamples const& samples,
    state::EditorContext const*              editor,
    std::optional<int64_t>                   subjectId,
    bool                                     thirdPerson
) {
    constexpr auto source = keyframe::CameraTimelineSource::Preview;
    auto const&    time   = samples.followTime ? samples.followTime : samples.cameraTime;
    if (!time || (samples.followTime && !editor)) return {};
    auto sample = samples.followTime ? editor->sampleFollowCamera(samples, subjectId, thirdPerson)
                                     : keyframe::sampleCameraTimeline(source, *time, {}, samples.entityTime);
    if (!sample || !core::camera::isFiniteCameraState(sample->state)) return {};
    static std::atomic_uint64_t serial{};
    return keyframe::publishCameraTimelineRenderContext(
        {*time, source, 0, std::move(sample), {}, serial.fetch_add(1, std::memory_order_relaxed) + 1}
    );
}
} // namespace

namespace detail {
void setOverlayEntityTimeOverride(std::optional<core::replay::ReplaySampleTime> const& entityTime) noexcept;
} // namespace detail

void AndroidGameRuntime::onGameRendererRenderCurrentFrame(void* gr, float partialTick) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire)) {
        if (isSanePtr(gr)) {
            mGameRenderer.store(gr, std::memory_order_release);
        }
        void* const ci = mClientInstance.load(std::memory_order_acquire);
        if (visuals::isReplayWorldEnvActive() && isSanePtr(ci) && isOnGameThread()) {
            updateLocalDimensionSnapshot(ci);
        }
        reapplyExportViewportOnGameThread(ci);
    }

    auto orig = reinterpret_cast<GameRendererRenderCurrentFrameFn>(loadOrigPtr(mOrigGameRendererRenderCurrentFrame));
    if (orig) {
        static thread_local core::replay::PreviewFrameState previewState;
        bool const  onGame        = isOnGameThread();
        float const nativePartial = partialTick;
        bool const active   = !isStopping() && isInWorld();
        uint64_t const poseGen = keyframe::previewPoseGeneration();
        auto const existing = keyframe::currentCameraTimelineRenderContext();
        core::replay::PreviewFrameInputs                    inputs;
        core::replay::EntityPoseSampler                     entityPoseSampler;
        state::EditorContext const*                         editor = nullptr;
        state::EditorContext const*                         followEditor = nullptr;
        std::optional<int64_t>                              subjectId;
        bool                                                thirdPerson = false;
        bool                                                preview      = false;
        bool                                                nonSpectator = false;
        if (active && onGame) {
            auto&           c = game::activeContext();
            nonSpectator      = playback::core::replay::isNonSpectatorSession(game::client::sessionState(c));
            std::lock_guard lock(c.mutex);
            preview = c.simulation.joined && !c.simulation.exportTimeline && !nonSpectator
                   && (!existing || existing->source != keyframe::CameraTimelineSource::Export);
            inputs.simPaused   = c.simulation.paused;
            inputs.levelPaused = c.simulation.levelPaused;
            entityPoseSampler  = c.entityPoseSampler;
            if (preview && c.editorContext) {
                auto const& camera       = c.presentation.camera;
                auto const  flags        = c.editorContext->previewFlags();
                inputs.clock             = c.editorContext->liveRenderClock();
                inputs.source.generation = c.generation;
                inputs.source.sessionId  = c.session.guard.sessionId;
                inputs.source.following  = c.presentation.observer.followActive;
                if (inputs.source.following) {
                    followEditor = c.editorContext;
                    if (camera.pose) {
                        editor      = c.editorContext;
                        subjectId   = c.presentation.observer.subjectActorId;
                        thirdPerson = camera.thirdPerson;
                    }
                }
                inputs.source.freeView = flags.previewFreeView;
                inputs.overridePartial = c.presentation.environment.partialTickOverride;
                inputs.parked          = camera.mode == game::CameraMode::Override && camera.pose.has_value();
                inputs.previewPaused   = flags.paused;
                inputs.seekPending     = c.seekPending.value_or(true) || flags.seekPending;
            }
        }
        keyframe::CameraTimelineRenderContextHandle context;
        core::replay::PreviewFrameSamples           samples;
        bool const exportActive       = existing && existing->source == keyframe::CameraTimelineSource::Export;
        bool const previewRenderReady = mCameraRenderEnabled.load(std::memory_order_acquire)
                                     && mReplayWorldJoined.load(std::memory_order_acquire);
        if (!preview) {
            previewState        = {};
            samples.worldPaused = inputs.simPaused || inputs.levelPaused;
            if (!exportActive) keyframe::setPreviewCameraApplied(false);
            if (float const alpha = presentationHooks.partialTick.load(); active && alpha >= 0) partialTick = alpha;
        } else {
            inputs.source.poseGeneration = poseGen;
            inputs.source.seekGeneration = core::replay::ReplayCameraController::previewSeekFinishCount();
            inputs.source.hasTimeline    = keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview);
            samples                      = core::replay::resolvePreviewFrame(previewState, inputs, nativePartial);
            partialTick                  = samples.worldPartial;
            if (!previewRenderReady) {
                keyframe::setPreviewCameraApplied(false);
            } else if (!existing) {
                context = previewFrame(samples, editor, subjectId, thirdPerson);
            }
        }
        std::optional<keyframe::CameraRenderState> renderCameraPose;
        auto const& renderContext = context ? context : existing;
        if (renderContext && renderContext->sample && core::camera::isFiniteCameraState(renderContext->sample->state))
            renderCameraPose = renderContext->sample->state;
        else if (!nonSpectator && mCameraOverrideActive.load(std::memory_order_acquire))
            renderCameraPose = mc::readCameraOverride(*this);
        auto const render = [&] {
            std::optional<ScopedFramePartial> scope;
            if (preview) {
                // Live frameAlpha equals nativePartial; keep it for resolveReplayTimeOfDay's daylight fraction.
                // Paused replay or invalid native input publishes the resolved partial to all alpha hooks.
                scope.emplace(samples.worldPaused || !std::isfinite(nativePartial) ? partialTick : -1.0f);
            }
            auto* ci = mClientInstance.load(std::memory_order_acquire);
            ScopedEntityRenderPose
                entityPoseScope(*this, ci, samples.entityTime, samples.worldPaused, entityPoseSampler);
            ScopedObserverRenderPose observerPoseScope(*this, ci, renderCameraPose);
            ScopedHiddenSubjectFlags hiddenSubjectScope(*this, ci);
            struct ScopedOverlayEntityTime {
                explicit ScopedOverlayEntityTime(std::optional<core::replay::ReplaySampleTime> const& t) noexcept {
                    detail::setOverlayEntityTimeOverride(t);
                }
                ~ScopedOverlayEntityTime() { detail::setOverlayEntityTimeOverride(std::nullopt); }
                ScopedOverlayEntityTime(ScopedOverlayEntityTime const&)            = delete;
                ScopedOverlayEntityTime& operator=(ScopedOverlayEntityTime const&) = delete;
            } overlayEntityTimeScope(samples.entityTime);
            if (active && onGame) game::world::internal::publishOverlayFollowForRender(*this, ci);
            bool const captureProjection = active && onGame && mCameraRenderEnabled.load(std::memory_order_acquire);
            if (captureProjection) {
                // Only a projection published during this scene can enter the submission queue.
                std::lock_guard lock(mCameraProjectionMutex);
                mProjectionQueue.clearLatest();
            }
            orig(gr, partialTick);
            if (captureProjection) enqueueCurrentCameraProjection();
        };
        // A follow sample lives only for this render. Keep the committed override and pause park intact.
        // Timeline follow preserves the preview flag across render frames; manual follow and free-cam clear it.
        if (!existing && preview && previewRenderReady) {
            bool const manualFollow =
                inputs.source.following
                && (samples.followTime && context && context->sample
                        ? context->sample->cameraId.empty()
                        : followEditor && followEditor->followingRecordedPlayer());
            if (!inputs.source.following || manualFollow) {
                keyframe::setPreviewCameraApplied(context && !samples.followTime);
            }
        }
        if (context) {
            auto const& pose = context->sample->state;
            if (!samples.followTime && mCameraOverrideActive.load(std::memory_order_acquire)) {
                auto const sanitized =
                    core::camera::sanitizeCameraOverridePose(pose.x, pose.y, pose.z, pose.yaw, pose.pitch, pose.fov);
                if (sanitized) {
                    std::lock_guard lock(mOverrideMutex);
                    if (mCameraOverride.active) {
                        auto const& p = *sanitized;
                        mCameraOverride = {true, p.x, p.y, p.z, p.yaw, p.pitch, p.fov};
                    }
                }
            }
            float const previousRoll = presentationHooks.roll.exchange(pose.roll);
            {
                keyframe::ScopedCameraTimelineRenderContext scope(context);
                render();
            }
            presentationHooks.roll.store(previousRoll);
            if (!samples.followTime && !isStopping()) keyframe::setLastPreviewPose(pose, poseGen);
            keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Preview, context);
        } else {
            render();
        }
        if (!mStopping.load() && isInWorld()) game::completeNativeScene(game::activeContext());
    }
}

namespace {
thread_local bool inGrantedClientTick{};

struct ScopedGrantedClientTick {
    bool previous = std::exchange(inGrantedClientTick, true);
    ~ScopedGrantedClientTick() { inGrantedClientTick = previous; }
};

[[nodiscard]] void* resolveHandRendererState(void* self, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(self) || a.itemInHandStateOwnerOff < 0 || a.itemInHandStateVtableOff < 0) return nullptr;
    void* owner = nullptr;
    if (!readProcessMemory(mc::stripTag(self) + a.itemInHandStateOwnerOff, sizeof(owner), &owner) || !isSanePtr(owner)) {
        return nullptr;
    }
    uintptr_t vtable = 0;
    if (!readProcessMemory(mc::stripTag(owner), sizeof(vtable), &vtable) || !isSaneAddr(vtable)) {
        return nullptr;
    }
    uintptr_t fn = 0;
    if (!readProcessMemory(mc::stripTag(vtable) + a.itemInHandStateVtableOff, sizeof(fn), &fn)
        || !isCodePtrInImage(fn, a)) {
        return nullptr;
    }
    auto* target = reinterpret_cast<void* (*)(void*)>(mc::stripTag(fn))(owner);
    return isSanePtr(target) ? target : nullptr;
}
} // namespace

namespace detail {
void observeHandRendererTick(void* renderer) noexcept;
} // namespace detail

void detail::itemInHandRendererTickDetour(void* self) {
    auto const orig = reinterpret_cast<decltype(&itemInHandRendererTickDetour)>(
        loadOrigPtr(presentationHooks.mOrigItemInHandRendererTick)
    );
    if (!orig) return;

    auto& runtime = AndroidGameRuntime::instance();
    if (runtime.isStopping() || !presentationHooks.itemInHandRendererTickHooked || !isSanePtr(self)
        || !runtime.isOnGameThread()) {
        return orig(self);
    }

    if (core::runtime::shouldStepOfflineHandClock(inGrantedClientTick)) {
        auto const& anchors = runtime.anchors();
        auto const  lastOff = anchors.itemInHandLastTimeOff;
        auto*       state   = resolveHandRendererState(self, anchors);
        int64_t     last{};
        if (state && lastOff >= 0 && readProcessMemory(mc::stripTag(state) + lastOff, sizeof(last), &last)) {
            auto const lastTime = core::runtime::offlineHandClockLastTime(std::chrono::steady_clock::now());
            auto const lastNs = std::chrono::duration_cast<std::chrono::nanoseconds>(lastTime.time_since_epoch());
            writeField<int64_t>(state, lastOff, lastNs.count());
        }
    }
    orig(self);
    if (!runtime.isStopping()) detail::observeHandRendererTick(resolveHandRendererState(self, runtime.anchors()));
}

void AndroidGameRuntime::onClientInstanceOnTick(void* ci, int nTick, int maxTick) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<ClientInstanceOnTickFn>(loadOrigPtr(mOrigClientInstanceOnTick));
    if (mStopping.load(std::memory_order_acquire) || !isOnGameThread()
        || ci != mClientInstance.load(std::memory_order_acquire)) {
        if (orig) orig(ci, nTick, maxTick);
        return;
    }
    // OfflineRenderBoundary owns the grant and completes it from the synchronous tick event.
    auto& context = game::activeContext();
    core::runtime::OfflineTickClaim claim{};
    bool external = false;
    {
        std::scoped_lock lock(mOfflineTickGateMutex, context.mutex);
        external = mOfflineTickGate.isActive() && context.simulation.gateClientTicks;
        if (external) {
            if (context.claimedGrant || !context.simulation.grantTick) return;
            context.claimedGrant = std::exchange(context.simulation.grantTick, {});
            claim = {true, context.claimedGrant};
        } else claim = mOfflineTickGate.claim();
    }
    if (!claim.controlled) {
        bool const replayTick = mReplayWorldJoined.load(std::memory_order_acquire);
        if (orig) orig(ci, nTick, maxTick);
        if (replayTick) emitClientTick(false);
        return;
    }
    if (!claim.token) return;
    auto const runGrantedTick = [&] {
        ScopedGrantedClientTick scope;
        if (orig) orig(ci, nTick, maxTick);
    };
    if (external) {
        runGrantedTick();
        bool const delivered = emitClientTick(true);
        std::lock_guard lock(context.mutex);
        if (context.claimedGrant == claim.token) {
            context.claimedGrant.reset();
            if (delivered) context.consumedGrant = claim.token;
            else if (context.simulation.gateClientTicks) context.simulation.grantTick = claim.token;
        }
        return;
    }

    std::function<int()> tickProvider;
    {
        std::lock_guard lock(mAppliedReplayTickProviderMutex);
        tickProvider = mAppliedReplayTickProvider;
    }
    int const tickBefore =
        tickProvider ? tickProvider() : static_cast<int>(mLevelTicks.load(std::memory_order_acquire));
    runGrantedTick();
    // Level ticks are suppressed for the entire gate. The token covers the
    // synchronous replay tick even when the paused level did no work.
    if (!emitClientTick(true)) return;
    int const tickAfter = tickProvider ? tickProvider() : static_cast<int>(mLevelTicks.load(std::memory_order_acquire));
    std::lock_guard lock(mOfflineTickGateMutex);
    (void)mOfflineTickGate.complete(*claim.token, tickBefore, tickAfter);
}

void AndroidGameRuntime::onTimerAdvanceTime(void* timer, float maxDelta, bool isSim) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<TimerAdvanceTimeFn>(loadOrigPtr(mOrigTimerAdvanceTime));
    if (orig) {
        orig(timer, maxDelta, isSim);
    }

    if (!mStopping.load(std::memory_order_acquire) && isSanePtr(timer) && isOnGameThread()
        && mOfflineTickGrantActive.load(std::memory_order_acquire)) {
        if (!mOfflineTickGrantConsumed.exchange(true, std::memory_order_acq_rel)) {
            if (mDetourAnchors.timerTicksOff >= 0) {
                int32_t const ticks = readField<int32_t>(timer, mDetourAnchors.timerTicksOff);
                if (ticks < 1) {
                    writeField<int32_t>(timer, mDetourAnchors.timerTicksOff, 1);
                }
            }
        }
    }
}

} // namespace playback::platform::android
