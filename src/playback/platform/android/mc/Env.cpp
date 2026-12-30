#include "playback/platform/android/mc/Env.h"

#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/core/replay/ReplayTypes.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/RuntimeInternal.h"

#include "playback/utils/Log.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace playback::platform::android {

using namespace detail;

void* detail::liveWeather(void* level, int32_t dimension, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(level) || a.dimensionWeatherOff < 0) return nullptr;
    auto lookup = reinterpret_cast<GetDimensionFn>(
        resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a)
    );
    if (!lookup) return nullptr;
    auto dim = lookup(level, dimension);
    if (!isSanePtr(dim.ptr)) return nullptr;
    auto* weather = readField<void*>(dim.ptr, a.dimensionWeatherOff);
    return isSanePtr(weather) ? weather : nullptr;
}

float detail::frameAlphaDetour(void* screen) {
    float const alpha = presentationHooks.partialTick.load();
    auto&       rt    = AndroidGameRuntime::instance();
    if (alpha >= 0 && !rt.isStopping() && rt.isInWorld()) return alpha;
    auto orig = reinterpret_cast<decltype(&frameAlphaDetour)>(loadOrigPtr(presentationHooks.alphaOriginal));
    return orig ? orig(screen) : 0.f;
}

void detail::renderLevelAlphaDetour(void* self, void* screen, void const* frame) {
    auto orig = reinterpret_cast<decltype(&renderLevelAlphaDetour)>(loadOrigPtr(presentationHooks.renderLevelOriginal));
    if (!orig) return;
    auto&       rt    = AndroidGameRuntime::instance();
    float const alpha = presentationHooks.partialTick.load();
    if (alpha < 0 || !isSanePtr(screen) || rt.isStopping() || !rt.isInWorld()) return orig(self, screen, frame);
    auto const& a     = rt.anchors();
    if (a.screenContextFrameAlphaOff < 0 || a.screenContextFrameAlphaIdxOff < -1) return orig(self, screen, frame);
    bool const scalar = a.screenContextFrameAlphaIdxOff == -1;
    auto const index  = scalar ? 0 : readField<uint8_t>(screen, a.screenContextFrameAlphaIdxOff);
    if (index >= 4) return orig(self, screen, frame);
    auto const offset = a.screenContextFrameAlphaOff + 4 * index;
    float saved;
    if (scalar && !readProcessMemory(mc::stripTag(screen) + offset, sizeof(saved), &saved))
        return orig(self, screen, frame);
    auto getter = reinterpret_cast<decltype(&frameAlphaDetour)>(loadOrigPtr(presentationHooks.alphaOriginal));
    if (!getter && !presentationHooks.alpha.load() && isCodePtrInImage(a.screenContextGetFrameAlphaVa, a))
        getter = reinterpret_cast<decltype(getter)>(mc::stripTag(a.screenContextGetFrameAlphaVa));
    saved = getter ? getter(screen) : readField<float>(screen, offset);
    if (!std::isfinite(saved)) return orig(self, screen, frame);
    auto set = [&](float value) {
        if (!scalar && isCodePtrInImage(a.screenContextSetFrameAlphaVa, a))
            reinterpret_cast<void (*)(void*, uint32_t, float)>(mc::stripTag(a.screenContextSetFrameAlphaVa))(
                screen,
                index,
                value
            );
        else writeField(screen, offset, value);
    };
    struct Restore {
        decltype(set)& setter;
        float          previous;
        ~Restore() { setter(previous); }
    } restore{set, saved};
    set(alpha);
    orig(self, screen, frame);
}

void AndroidGameRuntime::setForceHideHud(bool hide) noexcept { mForceHideHud.store(hide, std::memory_order_release); }

bool AndroidGameRuntime::isForceHideHud() const noexcept { return mForceHideHud.load(std::memory_order_acquire); }

namespace {
std::atomic<bool> startMenuEventReady{false};
std::atomic<bool> openReplaysRegistered{false};
} // namespace

void mc::setStartMenuEventReady(bool ready) noexcept { startMenuEventReady.store(ready, std::memory_order_release); }

bool mc::isStartMenuNativeUiHooked() noexcept {
    return startMenuEventReady.load(std::memory_order_acquire) && openReplaysRegistered.load(std::memory_order_acquire);
}

void AndroidGameRuntime::setNativeUiCallbacks(NativeUiCallbacks callbacks) {
    std::lock_guard lock(mNativeUiCallbacksMutex);
    mNativeUiCallbacks = std::move(callbacks);
    openReplaysRegistered.store(static_cast<bool>(mNativeUiCallbacks.onOpenReplays), std::memory_order_release);
    mHasLastHudSig = false;
    mLastHudSig    = 0;
}

bool AndroidGameRuntime::isNativeUiHooked() const noexcept { return mNativeUiHooked.load(std::memory_order_acquire); }

bool AndroidGameRuntime::isPauseUiMissingAfterOpen() const noexcept {
    return mPauseScreenSeen.load(std::memory_order_acquire)
        && !mPauseControlsBound.load(std::memory_order_acquire);
}

namespace {
bool isBiomeTemperatureHooked() noexcept;
bool isRainBiomeHooked() noexcept;
}

bool AndroidGameRuntime::isWorldEnvHooked() const noexcept {
    return mDimensionGetTimeOfDayHooked.load(std::memory_order_acquire)
        && mLrpTickRainHooked.load(std::memory_order_acquire) && isBiomeTemperatureHooked() && isRainBiomeHooked();
}

void AndroidGameRuntime::setSimPaused(bool paused) {
    auto apply = [this, paused](void* ci) {
        if (!isSanePtr(ci)) return;
        AndroidGameAnchors const& a = mDetourAnchors;
        if (a.ciMinecraftOff < 0 || !isCodePtrInImage(a.mcSetSimTimePauseVa, a)) return;

        void* mc = readField<void*>(ci, a.ciMinecraftOff);
        if (!isSanePtr(mc)) return;

        reinterpret_cast<McSetSimTimePauseFn>(mc::stripTag(a.mcSetSimTimePauseVa))(mc, paused);
    };
    if (isOnGameThread()) return apply(mClientInstance.load(std::memory_order_acquire));
    enqueueGameTask(apply);
}

EnvironmentGuard::EnvironmentGuard(uint64_t generation, uint64_t session, std::string levelId, std::string worldName)
: world{generation, session, AndroidGameRuntime::instance().readLocalDimensionId()},
  expectedLevelId(std::move(levelId)),
  expectedWorldName(std::move(worldName)) {}

bool AndroidGameRuntime::passesWorldWriteGuardOnGameThread(EnvironmentGuard const& guard, void* level) const {
    if (!mInWorld.load(std::memory_order_acquire) || isDimensionTransitionScreenVisible()) return false;
    void* const clientLevel = mClientLevel.load(std::memory_order_acquire);
    if (clientLevel && level != clientLevel) return false;

    if (guard.world.sessionId && game::currentGuard(game::activeContext()) != guard.world) return false;
    std::lock_guard lock(mDimensionMutex);
    if (!guard.expectedLevelId.empty()) {
        return mObservedLevelId.empty() || mObservedLevelId == guard.expectedLevelId;
    }
    return guard.expectedWorldName.empty() || mObservedWorldName.empty()
        || mObservedWorldName == guard.expectedWorldName;
}

void AndroidGameRuntime::applyWorldTimeAsync(
    int32_t                 ticks,
    EnvApplyCallback        onComplete,
    EnvironmentGuard const& guard
) {
    enqueueGameTask(
        [this, ticks, guard, onComplete = std::move(onComplete)](void* ci) {
            EnvApplyResult result{onComplete};
            if (!isSanePtr(ci)) return;
            AndroidGameAnchors const& a = mDetourAnchors;
            if (!a.hasWorldTimeHooks()) {
                if (!mLoggedWorldTimeUnresolved.exchange(true, std::memory_order_acq_rel)) {
                    playback::log::warn(
                        game::activeContext(),
                        "AndroidGameRuntime: Level::setTime anchor unresolved; applyWorldTime disabled"
                    );
                }
                return;
            }

            // CI::getLevel is an 8-byte forwarder returning a raw Level* in x0. Call the live vtable
            // slot rather than the resolved VA so a subclass dispatches correctly.
            if (!isCodePtrInImage(a.ciGetLevelVa, a) || a.ciGetLevelSlot < 0) return;
            uintptr_t       getLevel = a.ciGetLevelVa;
            uintptr_t const ciVt     = readField<uintptr_t>(ci, 0);
            if (isSaneAddr(ciVt) && mc::stripTag(ciVt) == mc::stripTag(a.vtableClientInstance)) {
                uintptr_t const slotFn =
                    readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(ciVt)), a.ciGetLevelSlot * 8);
                if (isCodePtrInImage(slotFn, a)) getLevel = slotFn;
            }
            void* level = reinterpret_cast<CiPtrFn>(mc::stripTag(getLevel))(ci);
            if (!isSanePtr(level)) return;

            uintptr_t       fn = 0;
            uintptr_t const vt = readField<uintptr_t>(level, 0);
            if (isSaneAddr(vt) && mc::stripTag(vt) == mc::stripTag(a.vtableLevel)) {
                uintptr_t const slotFn =
                    readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(vt)), a.levelSetTimeSlot * 8);
                if (isCodePtrInImage(slotFn, a)) fn = slotFn;
            }
            if (fn == 0 && isCodePtrInImage(a.levelSetTimeVa, a)) fn = a.levelSetTimeVa;
            if (fn == 0) return;

            // setTime dereferences the time manager and is not null-safe. An unresolved offset, or a
            // null pointer at ClientLevel+levelTimeManagerOff, skips the call.
            if (!timeManagerReady(level, a.levelTimeManagerOff)) return;
            if (!passesWorldWriteGuardOnGameThread(guard, level)) return;
            reinterpret_cast<LevelSetTimeFn>(mc::stripTag(fn))(level, ticks);
            result.applied = true;
        },
        /*notifyOnDiscard=*/true
    );
}

namespace detail {
enum class LevelSimPauseResult : uint8_t { Applied, NoLevel, Failed };
} // namespace detail

namespace {
thread_local detail::LevelSimPauseResult gLastLevelSimPausedResult = detail::LevelSimPauseResult::Failed;
} // namespace

void AndroidGameRuntime::setLevelSimPaused(bool paused) {
    static std::atomic<bool> sLoggedMissing{false};
    static std::atomic<bool> sLoggedVerifyFailed{false};
    gLastLevelSimPausedResult = detail::LevelSimPauseResult::Failed;
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)) {
        return;
    }
    if (!mDetourAnchors.hasLevelSimPauseHooks()
        || mDetourAnchors.levelSetSimPausedSlot + 1 >= mDetourAnchors.levelSlotCount) {
        if (!sLoggedMissing.exchange(true, std::memory_order_acq_rel)) {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: Level::setSimPaused hooks unresolved; setLevelSimPaused disabled"
            );
        }
        return;
    }
    auto apply = [this, paused](void* ci) -> detail::LevelSimPauseResult {
        AndroidGameAnchors const& a = mDetourAnchors;
        if (!isSanePtr(ci)) return detail::LevelSimPauseResult::NoLevel;
        if (!a.hasLevelSimPauseHooks() || a.levelSetSimPausedSlot + 1 >= a.levelSlotCount) {
            if (!sLoggedMissing.exchange(true, std::memory_order_acq_rel)) {
                playback::log::warn(
                    game::activeContext(),
                    "AndroidGameRuntime: Level::setSimPaused hooks unresolved; setLevelSimPaused disabled"
                );
            }
            return detail::LevelSimPauseResult::Failed;
        }
        uintptr_t       getLevel = a.ciGetLevelVa;
        uintptr_t const ciVt     = readField<uintptr_t>(ci, 0);
        if (isSaneAddr(ciVt) && mc::stripTag(ciVt) == mc::stripTag(a.vtableClientInstance)) {
            uintptr_t const slotFn =
                readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(ciVt)), a.ciGetLevelSlot * 8);
            if (isCodePtrInImage(slotFn, a)) getLevel = slotFn;
        }
        if (!isCodePtrInImage(getLevel, a)) return detail::LevelSimPauseResult::Failed;
        void* level = reinterpret_cast<CiPtrFn>(mc::stripTag(getLevel))(ci);
        if (!isSanePtr(level)) return detail::LevelSimPauseResult::NoLevel;

        uintptr_t const vt = readField<uintptr_t>(level, 0);
        if (!isSaneAddr(vt)) {
            if (!sLoggedVerifyFailed.exchange(true, std::memory_order_acq_rel)) {
                playback::log::warn(
                    game::activeContext(),
                    "AndroidGameRuntime: Level::setSimPaused vtable invalid; setLevelSimPaused disabled"
                );
            }
            return detail::LevelSimPauseResult::Failed;
        }
        auto const setFn = mc::stripTag(readField<uintptr_t>(
            reinterpret_cast<void const*>(mc::stripTag(vt)), static_cast<size_t>(a.levelSetSimPausedSlot) * 8
        ));
        auto const getFn = mc::stripTag(readField<uintptr_t>(
            reinterpret_cast<void const*>(mc::stripTag(vt)), static_cast<size_t>(a.levelSetSimPausedSlot + 1) * 8
        ));
        uint32_t           setInsn[2]{}, getInsn[2]{};
        constexpr uint32_t kRet = 0xD65F03C0u;
        // STRB w1, [x0, #imm12]; RET  and  LDRB w0, [x0, #imm12]; RET on the same byte offset.
        bool const verified = isCodePtrInImage(setFn, a) && isCodePtrInImage(getFn, a)
                           && readProcessMemory(setFn, sizeof(setInsn), setInsn)
                           && readProcessMemory(getFn, sizeof(getInsn), getInsn)
                           && setInsn[1] == kRet && getInsn[1] == kRet
                           && (setInsn[0] & 0xFFC003FFu) == 0x39000001u
                           && (getInsn[0] & 0xFFC003FFu) == 0x39400000u
                           && ((setInsn[0] >> 10) & 0xFFFu) == ((getInsn[0] >> 10) & 0xFFFu);
        if (!verified) {
            if (!sLoggedVerifyFailed.exchange(true, std::memory_order_acq_rel)) {
                playback::log::warn(
                    game::activeContext(),
                    "AndroidGameRuntime: Level::setSimPaused STRB/LDRB verification failed; setLevelSimPaused disabled"
                );
            }
            return detail::LevelSimPauseResult::Failed;
        }
        using LevelSetSimPausedFn = void (*)(void*, bool);
        reinterpret_cast<LevelSetSimPausedFn>(setFn)(level, paused);
        return detail::LevelSimPauseResult::Applied;
    };
    if (isOnGameThread()) {
        gLastLevelSimPausedResult = apply(mClientInstance.load(std::memory_order_acquire));
        return;
    }
    enqueueGameTask([apply = std::move(apply)](void* ci) { (void)apply(ci); });
}

namespace detail {
LevelSimPauseResult trySetLevelSimPausedWithStatus(AndroidGameRuntime& rt, bool paused) {
    gLastLevelSimPausedResult = LevelSimPauseResult::Failed;
    if (!rt.isOnGameThread()) return LevelSimPauseResult::Failed;
    rt.setLevelSimPaused(paused);
    return gLastLevelSimPausedResult;
}

bool trySetLevelSimPaused(AndroidGameRuntime& rt, bool paused) {
    return trySetLevelSimPausedWithStatus(rt, paused) == LevelSimPauseResult::Applied;
}
} // namespace detail

void AndroidGameRuntime::pinWeatherAsync(
    float                   rain,
    float                   lightning,
    float                   fog,
    bool                    writeFog,
    EnvApplyCallback        onComplete,
    EnvironmentGuard const& guard
) {
    enqueueGameTask(
        [this, rain, lightning, fog, writeFog, guard, onComplete = std::move(onComplete)](void* ci) {
            EnvApplyResult result{onComplete};
            if (!isSanePtr(ci) || (writeFog && (!mDetourAnchors.hasWeatherFogAnchors() || !std::isfinite(fog)))) return;
            AndroidGameAnchors const& a     = mDetourAnchors;
            bool const                ready = a.clientLevelGetDimensionSlot >= 0 && a.dimensionWeatherOff >= 0
                            && a.weatherRainTargetOff >= 0 && a.weatherLightningTargetOff >= 0
                            && isCodePtrInImage(a.ciGetLevelVa, a) && a.ciGetLevelSlot >= 0;
            if (!ready) {
                if (!mLoggedWeatherPinUnresolved.exchange(true, std::memory_order_acq_rel)) {
                    playback::log::warn(
                        game::activeContext(),
                        "AndroidGameRuntime: weather pin anchors unresolved; pinWeather disabled"
                    );
                }
                return;
            }

            uintptr_t       getLevel = a.ciGetLevelVa;
            uintptr_t const ciVt     = readField<uintptr_t>(ci, 0);
            if (isSaneAddr(ciVt) && mc::stripTag(ciVt) == mc::stripTag(a.vtableClientInstance)) {
                uintptr_t const slotFn =
                    readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(ciVt)), a.ciGetLevelSlot * 8);
                if (isCodePtrInImage(slotFn, a)) getLevel = slotFn;
            }
            void* level = reinterpret_cast<CiPtrFn>(mc::stripTag(getLevel))(ci);
            if (!isSanePtr(level)) return;
            if (!passesWorldWriteGuardOnGameThread(guard, level)) return;
            auto* weather = liveWeather(level, guard.world.dimensionId, a);
            if (!weather) return;
            writeField(weather, a.weatherRainTargetOff, rain);
            writeField(weather, a.weatherLightningTargetOff, lightning);
            if (writeFog) writeField(weather, a.weatherFogLevelOff, fog);
            result.applied = true;
        },
        /*notifyOnDiscard=*/true
    );
}

void AndroidGameRuntime::setDaylightCycleStoppedAsync(
    bool                    stopped,
    EnvApplyCallback        onComplete,
    EnvironmentGuard const& guard
) {
    enqueueGameTask(
        [this, stopped, guard, onComplete = std::move(onComplete)](void* ci) {
            EnvApplyResult result{onComplete};
            if (!isSanePtr(ci)) return;
            AndroidGameAnchors const& a = mDetourAnchors;

            SetWorldClockStoppedFn const setStoppedFn =
                isCodePtrInImage(a.worldClockSetStoppedVa, a)
                    ? reinterpret_cast<SetWorldClockStoppedFn>(mc::stripTag(a.worldClockSetStoppedVa))
                    : nullptr;
            if (a.levelTimeManagerOff < 0 || a.tickTimeManagerClockRegistryOff < 0 || a.worldClockRegistryKeysOff < 0
                || a.worldClockRegistryValuesOff < 0 || (!setStoppedFn && a.worldClockStoppedFlagOff < 0)) {
                if (!mLoggedDaylightStopUnresolved.exchange(true, std::memory_order_acq_rel)) {
                    playback::log::warn(
                        game::activeContext(),
                        "AndroidGameRuntime: WorldClock anchors unresolved; setDaylightCycleStopped disabled"
                    );
                }
                return;
            }

            if (!isCodePtrInImage(a.ciGetLevelVa, a) || a.ciGetLevelSlot < 0) return;
            uintptr_t       getLevel = a.ciGetLevelVa;
            uintptr_t const ciVt     = readField<uintptr_t>(ci, 0);
            if (isSaneAddr(ciVt) && mc::stripTag(ciVt) == mc::stripTag(a.vtableClientInstance)) {
                uintptr_t const slotFn =
                    readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(ciVt)), a.ciGetLevelSlot * 8);
                if (isCodePtrInImage(slotFn, a)) getLevel = slotFn;
            }
            void* level = reinterpret_cast<CiPtrFn>(mc::stripTag(getLevel))(ci);
            if (!isSanePtr(level)) return;

            if (!passesWorldWriteGuardOnGameThread(guard, level)) return;
            result.applied = setDaylightCycleStoppedInLevel(
                level,
                a.levelTimeManagerOff,
                a.tickTimeManagerClockCtrlOff,
                a.tickTimeManagerClockRegistryOff,
                a.worldClockRegistryKeysOff,
                a.worldClockRegistryValuesOff,
                a.worldClockStoppedFlagOff,
                setStoppedFn,
                stopped
            );
        },
        /*notifyOnDiscard=*/true
    );
}

bool AndroidGameRuntime::pinWeatherOnGameThread(void* level, float rain, float lightning) noexcept {
    if (!isSanePtr(level)) return false;
    AndroidGameAnchors const& a = mDetourAnchors;
    if (a.clientLevelGetDimensionSlot < 0 || a.dimensionWeatherOff < 0 || a.weatherRainTargetOff < 0
        || a.weatherLightningTargetOff < 0) {
        return false;
    }

    // Prefer the live ClientLevel slot. The resolved VA is the fallback when the vtable word is not
    // a code pointer in the image (a relocated slot, or a test double).
    uintptr_t       fn = 0;
    uintptr_t const vt = readField<uintptr_t>(level, 0);
    if (isSaneAddr(vt)) {
        uintptr_t const slotFn =
            readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(vt)), a.clientLevelGetDimensionSlot * 8);
        if (isCodePtrInImage(slotFn, a)) fn = slotFn;
    }
    if (fn == 0 && isCodePtrInImage(a.clientLevelGetDimensionVa, a)) fn = a.clientLevelGetDimensionVa;
    if (fn == 0) return false;

    // Non-trivial destructor so AAPCS64 returns the WeakRef through x8. The pin only reads the
    // object pointer: releasing the control block would run the game's destructor and can free the
    // Dimension out from under the renderer. The 16 bytes are discarded.
    int32_t const localId = readLocalDimensionId();
    WeakRefSret   ref =
        reinterpret_cast<GetDimensionFn>(mc::stripTag(fn))(level, localId >= 0 ? localId : kOverworldDimensionType);
    void* const dimension = ref.ptr;
    if (!isSanePtr(dimension)) return false;
    return pinWeatherTargets(
        dimension,
        a.dimensionWeatherOff,
        a.weatherRainTargetOff,
        a.weatherLightningTargetOff,
        rain,
        lightning
    );
}

namespace {
thread_local bool     gLastSimTimeScaleResult = false;
std::atomic<uint64_t> gHudDriveEpoch{0};
} // namespace

void AndroidGameRuntime::setSimTimeScale(float scale) {
    gLastSimTimeScaleResult = false;
    float const clamped     = core::replay::clampReplaySimTimeScale(scale);
    auto        apply       = [this, clamped](void* ci) -> bool {
        if (!isSanePtr(ci)) return false;
        AndroidGameAnchors const& a = mDetourAnchors;
        if (a.ciMinecraftOff < 0 || !isCodePtrInImage(a.mcSetSimTimeScaleVa, a)) return false;

        void* mc = readField<void*>(ci, a.ciMinecraftOff);
        if (!isSanePtr(mc)) return false;

        reinterpret_cast<McSetSimTimeScaleFn>(mc::stripTag(a.mcSetSimTimeScaleVa))(mc, clamped);
        return true;
    };
    if (mStopping.load(std::memory_order_acquire)) return;
    if (isOnGameThread()) {
        gLastSimTimeScaleResult = apply(mClientInstance.load(std::memory_order_acquire));
        return;
    }
    if (!mUpdateHooked.load(std::memory_order_acquire)) return;
    enqueueGameTask([apply = std::move(apply)](void* ci) { (void)apply(ci); });
}

namespace detail {
bool trySetReplaySimTimeScale(AndroidGameRuntime& rt, float scale) {
    gLastSimTimeScaleResult = false;
    if (!rt.isOnGameThread()) return false;
    rt.setSimTimeScale(scale);
    return gLastSimTimeScaleResult;
}
} // namespace detail

bool AndroidGameRuntime::onOptionsGetHideHud(void* self) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (mForceHideHud.load(std::memory_order_acquire) && !mStopping.load(std::memory_order_acquire)) {
        return true;
    }
    auto orig = reinterpret_cast<OptionsGetBoolFn>(loadOrigPtr(mOrigOptionsGetHideHud));
    return orig ? orig(self) : false;
}

uint32_t AndroidGameRuntime::onHudScreenControllerTick(void* ctrl) {
    DetourDepthGuard   depthGuard(mActiveDetours);
    ScopedHudEvalGuard hudEvalGuard;
    captureScreenModelFromController(ctrl, "hudTick");
    auto     orig  = reinterpret_cast<MscTickFn>(loadOrigPtr(mOrigHscTick));
    uint32_t dirty = orig ? orig(ctrl) : 0u;

    static thread_local struct {
        void*    ctrl{nullptr};
        void*    level{nullptr};
        void*    screenModel{nullptr};
        uint64_t worldSession{0};
        uint64_t launchGen{0};
        uint64_t epoch{0};
        uint8_t  wantCreative{0};
        uint8_t  wantSpectator{0};
        bool     valid{false};
    } sLastHudDrive;
    if (mStopping.load(std::memory_order_acquire)) {
        sLastHudDrive = {};
    } else {
        int const                 mode = presentationHooks.drivenHudGameType.load(std::memory_order_acquire);
        AndroidGameAnchors const& a    = mDetourAnchors;
        if (mode < 0 || visuals::isWholeHudHiddenNow() || !isSanePtr(ctrl)) {
            sLastHudDrive = {};
        } else if (a.hscIsCreativeOff >= 0 && a.hscIsSpectatorOff >= 0) {
            void* const    level         = mClientLevel.load(std::memory_order_acquire);
            void* const    screenModel   = mScreenModel.load(std::memory_order_acquire);
            uint64_t const worldSession  = worldSessionId();
            uint64_t const launchGen     = mLaunchGeneration.load(std::memory_order_acquire);
            uint64_t const epoch         = gHudDriveEpoch.load(std::memory_order_acquire);
            uint8_t const  wantCreative  = (mode == 1) ? 1u : 0u;
            uint8_t const  wantSpectator = (mode == kGameTypeSpectator) ? 1u : 0u;
            uint8_t const  curCreative   = readField<uint8_t>(ctrl, a.hscIsCreativeOff);
            uint8_t const  curSpectator  = readField<uint8_t>(ctrl, a.hscIsSpectatorOff);
            bool const     targetChanged = (!sLastHudDrive.valid || sLastHudDrive.ctrl != ctrl
                                        || sLastHudDrive.level != level
                                        || sLastHudDrive.screenModel != screenModel
                                        || sLastHudDrive.worldSession != worldSession
                                        || sLastHudDrive.launchGen != launchGen
                                        || sLastHudDrive.epoch != epoch
                                        || sLastHudDrive.wantCreative != wantCreative
                                        || sLastHudDrive.wantSpectator != wantSpectator);
            bool const     reverted      = (curCreative != wantCreative || curSpectator != wantSpectator);
            if (reverted) {
                writeField<uint8_t>(ctrl, a.hscIsCreativeOff, wantCreative);
                writeField<uint8_t>(ctrl, a.hscIsSpectatorOff, wantSpectator);
            }
            if (targetChanged) {
                // ui::DirtyFlag::UpdateBinds (0x1) | ui::DirtyFlag::GlobalLayout (0x4):
                // lay out hotbar slots together on mode transitions without steady-state churn.
                dirty |= 0x1u | 0x4u;
            }
            sLastHudDrive = {ctrl, level, screenModel, worldSession, launchGen, epoch, wantCreative, wantSpectator, true};
        }
        std::function<NativeUiSnapshot()> queryFn;
        {
            std::lock_guard lock(mNativeUiCallbacksMutex);
            queryFn = mNativeUiCallbacks.querySnapshot;
        }
        if (queryFn) {
            NativeUiSnapshot const snap           = queryFn();
            bool const             hudVisEnabled  = mHudVisibilityEnabled.load(std::memory_order_acquire);
            bool const             recCtrlEnabled = mRecordControlsEnabled.load(std::memory_order_acquire);
            uint64_t const         hudVisBits     = hudVisEnabled
                                                      ? ((static_cast<uint64_t>(snap.wholeHudHidden ? 1u : 0u) << 16)
                                             | (static_cast<uint64_t>(snap.chatHidden ? 1u : 0u) << 17)
                                             | (static_cast<uint64_t>(snap.bossBarHidden ? 1u : 0u) << 18)
                                             | (static_cast<uint64_t>(snap.titleHidden ? 1u : 0u) << 19)
                                             | (static_cast<uint64_t>(snap.scoreboardHidden ? 1u : 0u) << 20)
                                             | (static_cast<uint64_t>(snap.actionBarHidden ? 1u : 0u) << 21)
                                             | (static_cast<uint64_t>(snap.touchMovementHidden ? 1u : 0u) << 25))
                                                      : 0u;
            uint64_t const         recCtrlBits =
                recCtrlEnabled ? (static_cast<uint64_t>(static_cast<uint8_t>(snap.recordState))
                                  | (static_cast<uint64_t>(static_cast<uint8_t>(snap.indicatorPos)) << 8)
                                  | (static_cast<uint64_t>(snap.thumbnailPending ? 1u : 0u) << 22)
                                  | (static_cast<uint64_t>(static_cast<uint32_t>(snap.recordedTicks / 20)) << 32))
                                       : 0u;
            uint64_t const sig = recCtrlBits | hudVisBits | (static_cast<uint64_t>(recCtrlEnabled ? 1u : 0u) << 23)
                               | (static_cast<uint64_t>(hudVisEnabled ? 1u : 0u) << 24);
            std::lock_guard lock(mNativeUiCallbacksMutex);
            if (!mHasLastHudSig || sig != mLastHudSig) {
                mLastHudSig     = sig;
                mHasLastHudSig  = true;
                dirty          |= 0x1u;
            }
        }
    }

    return dirty;
}

bool AndroidGameRuntime::HookOwner::onHscShowSurvivalUi(void* controller) {
    auto&              rt = AndroidGameRuntime::instance();
    DetourDepthGuard   depthGuard(rt.mActiveDetours);
    ScopedHudEvalGuard hudEvalGuard;
    auto               orig  = reinterpret_cast<bool (*)(void*)>(loadOrigPtr(rt.mHookOwner->mOrigHscShowSurvivalUi));
    bool const         value = orig ? orig(controller) : false;
    if (rt.mStopping.load(std::memory_order_acquire)) return value;
    int const mode = presentationHooks.drivenHudGameType.load(std::memory_order_acquire);
    if (mode >= 0 && !visuals::isWholeHudHiddenNow()) {
        return mode != 1 && mode != kGameTypeSpectator;
    }
    return value;
}

bool AndroidGameRuntime::HookOwner::onActorIsSpectator(void* actor) {
    auto&            rt = AndroidGameRuntime::instance();
    DetourDepthGuard depthGuard(rt.mActiveDetours);
    if (inHudEval() && isSanePtr(actor)) {
        int const mode = presentationHooks.drivenHudGameType.load(std::memory_order_acquire);
        if (mode >= 0 && !visuals::isWholeHudHiddenNow() && isLocalPlayerActor(actor)) {
            return mode == kGameTypeSpectator;
        }
    }
    auto orig = reinterpret_cast<ActorBoolFn>(loadOrigPtr(rt.mHookOwner->mOrigActorIsSpectator));
    return orig ? orig(actor) : false;
}

float AndroidGameRuntime::onDimensionGetTimeOfDay(void* dim, int32_t time, float alpha) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<DimensionGetTimeOfDayFn>(loadOrigPtr(mOrigDimensionGetTimeOfDay));
    if (!mStopping.load(std::memory_order_acquire)) {
        float const overrideAlpha = presentationHooks.partialTick.load();
        if (overrideAlpha >= 0) alpha = overrideAlpha;
        int   whole = time;
        float frac  = alpha;
        if (visuals::resolveReplayTimeOfDay(whole, frac)) {
            return orig ? orig(dim, whole, overrideAlpha >= 0 ? overrideAlpha : frac) : 0.0f;
        }
    }
    return orig ? orig(dim, time, alpha) : 0.0f;
}

namespace {
// Sampled on the game thread from LevelRendererPlayer::mCameraUnderLiquid; read-acquire on render thread.
std::atomic<bool> sCameraUnderLiquid{false};

struct SavedFog {
    game::WorldGuard guard{};
    void*            weather{};
    float            level{};
};
std::mutex sFogMutex;
SavedFog   sSavedFogWeather;

void setCameraUnderLiquid(bool underLiquid) noexcept {
    sCameraUnderLiquid.store(underLiquid, std::memory_order_release);
}

Biome const* findRainCapableBiome(void* level, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(level) || !isRainBiomeHooked()) return nullptr;
    auto const getRegistry = reinterpret_cast<CiPtrFn>(
        resolveInstanceVtableFn(level, a.levelGetBiomeRegistrySlot, 0, a)
    );
    if (!getRegistry) return nullptr;
    auto const* registry = getRegistry(level);
    if (!isSanePtr(registry)) return nullptr;
    auto const begin = mc::stripTag(readField<uintptr_t>(registry, a.biomeRegistryVecOff));
    auto const end = mc::stripTag(readField<uintptr_t>(registry, a.biomeRegistryVecOff + sizeof(void*)));
    if (!isSaneAddr(begin) || !isSaneAddr(end) || end <= begin || (end - begin) % sizeof(void*)) return nullptr;
    auto const count = (end - begin) / sizeof(void*);
    if (count > 65536u) return nullptr; // lookupById indexes the vector with a 16-bit ID.
    using Lookup = Biome const* (*)(void const*, uint16_t);
    auto const lookup = reinterpret_cast<Lookup>(mc::stripTag(a.biomeRegistryLookupByIdVa));
    auto const candidate = [&](size_t id) -> Biome const* {
        if (id >= count) return nullptr;
        auto const* biome = lookup(registry, static_cast<uint16_t>(id));
        return isSanePtr(biome) && readField<uint8_t>(biome, a.biomeRainOff) ? biome : nullptr;
    };
    // Prefer the vanilla plains and forest IDs; custom registries may leave holes.
    if (auto* plains = candidate(1)) return plains;
    if (auto* forest = candidate(4)) return forest;
    for (size_t i = 0; i < count; ++i) {
        if (auto* biome = candidate(i)) return biome;
    }
    return nullptr;
}

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
using BiomeGetTemperatureFn = float (*)(void const* biome, void const* blockSource, void const* pos);

// Singleton lifetime required by detail::HookHandle.
struct EnvHookState {
    detail::HookHandle biomeGetTemperatureHook{};
    void*              origBiomeGetTemperature{nullptr};
    std::atomic<bool>  biomeGetTemperatureHooked{false};
    detail::HookHandle rainBiomeHook{};
    void*              origRainBiome{nullptr};
    std::atomic<bool>  rainBiomeHooked{false};
};

EnvHookState& envHookState() noexcept {
    static EnvHookState state;
    return state;
}

// Older tickRain calls lookupById directly; newer versions pass a BlockPos reference to getBiome.
template <typename Arg>
Biome const* rainBiomeDetour(void const* self, Arg arg) {
    auto orig = reinterpret_cast<decltype(&rainBiomeDetour<Arg>)>(loadOrigPtr(envHookState().origRainBiome));
    auto const* biome = orig ? orig(self, arg) : nullptr;
    if (!visuals::isInTickRain()) return biome;
    auto const* fallback = visuals::rainFallbackBiome();
    auto& rt = AndroidGameRuntime::instance();
    if (!fallback || rt.isStopping() || !visuals::isReplayWorldEnvActive() || !isSanePtr(biome)) return biome;
    auto const off = rt.anchors().biomeRainOff;
    return off >= 0 && !readField<uint8_t>(biome, off) ? fallback : biome;
}

float biomeGetTemperatureDetour(void const* biome, void const* blockSource, void const* pos) {
    auto& rt   = AndroidGameRuntime::instance();
    auto  orig = reinterpret_cast<BiomeGetTemperatureFn>(loadOrigPtr(envHookState().origBiomeGetTemperature));
    if (!rt.isStopping() && visuals::isReplayWorldEnvActive() && visuals::isInTickRain()) {
        auto const mode = visuals::activeWeatherMode();
        if (mode == visuals::ReplayWeatherMode::Snow) return 0.0f;
        if (mode == visuals::ReplayWeatherMode::Rain || mode == visuals::ReplayWeatherMode::Thunder) return 0.8f;
    }
    return orig ? orig(biome, blockSource, pos) : 0.0f;
}
#endif

bool isBiomeTemperatureHooked() noexcept {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    return envHookState().biomeGetTemperatureHooked.load(std::memory_order_acquire);
#else
    return false;
#endif
}

bool isRainBiomeHooked() noexcept {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    return envHookState().rainBiomeHooked.load(std::memory_order_acquire);
#else
    return false;
#endif
}
} // namespace

namespace detail {
void resetWorldEnvFrameCaches() noexcept {
    gHudDriveEpoch.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard lock(sFogMutex);
    sSavedFogWeather = {};
    setCameraUnderLiquid(false);
}

bool hasSavedWeatherFog(game::WorldGuard guard) noexcept {
    std::lock_guard lock(sFogMutex);
    return sSavedFogWeather.weather && sSavedFogWeather.guard == guard;
}

// Both presentation writes and rain ticks borrow the same original fog until both overrides end.
void applyWeatherFog(game::WorldGuard guard, void* weather, AndroidGameAnchors const& a,
                     bool disable, visuals::ReplayWeatherMode mode) noexcept {
    if (!weather || !a.hasWeatherFogAnchors()) return;
    std::lock_guard lock(sFogMutex);
    auto& saved = sSavedFogWeather;
    if (saved.guard != guard || saved.weather != weather) saved = {};
    if (!disable && mode == visuals::ReplayWeatherMode::Recorded) {
        if (saved.weather) writeField(weather, a.weatherFogLevelOff, saved.level);
        saved = {};
        return;
    }
    if (!saved.weather) {
        float const level = readField<float>(weather, a.weatherFogLevelOff);
        if (!std::isfinite(level)) return;
        saved = {guard, weather, level};
    }
    writeField(weather, a.weatherFogLevelOff, disable ? 0.f : visuals::targetFogLevelForMode(mode));
}
} // namespace detail

void AndroidGameRuntime::onLrpTickRain(void* lrp) {
    DetourDepthGuard depthGuard(mActiveDetours);

    AndroidGameAnchors const& a = mDetourAnchors;
    auto orig = reinterpret_cast<LrpTickRainFn>(loadOrigPtr(mOrigLrpTickRain));
    if (isStopping() || !isInWorld()) {
        resetWorldEnvFrameCaches();
        if (orig) orig(lrp);
        return;
    }
    if (!hasObservedLocalDimension()) {
        setCameraUnderLiquid(false);
        if (orig) orig(lrp);
        return;
    }
    auto& ctx = game::activeContext();
    auto const guard = game::currentGuard(ctx);
    {
        std::lock_guard lock(sFogMutex);
        if (sSavedFogWeather.guard != guard) sSavedFogWeather = {};
    }
    setCameraUnderLiquid(false);
    if (a.lrpCameraUnderLiquidOff >= 0 && isSanePtr(lrp)) {
        uint8_t underLiquid = 0;
        if (readProcessMemory(
                mc::stripTag(lrp) + static_cast<uintptr_t>(a.lrpCameraUnderLiquidOff),
                sizeof(underLiquid),
                &underLiquid
            )) {
            setCameraUnderLiquid(underLiquid != 0);
        }
    }

    using Mode = visuals::ReplayWeatherMode;
    auto fogState = [&] {
        std::lock_guard lock(ctx.mutex);
        bool const current = ctx.presentationGuard == guard && visuals::isReplayWorldEnvActive();
        return std::pair{current && ctx.presentation.environment.disableFog,
                         current ? visuals::activeWeatherMode() : Mode::Recorded};
    };
    auto const [disable, mode] = fogState();
    if (!disable && mode == Mode::Recorded && !hasSavedWeatherFog(guard)) {
        if (orig) orig(lrp);
        return;
    }
    auto resolve = [&]() -> void* {
        if (!a.hasWeatherFogAnchors() || isStopping() || !isInWorld() || !hasObservedLocalDimension()
            || game::currentGuard(ctx) != guard) return nullptr;
        return liveWeather(mClientLevel.load(std::memory_order_acquire), guard.dimensionId, a);
    };
    auto* weather = resolve();
    applyWeatherFog(guard, weather, a, disable, mode);
    if (mode == Mode::Clear || mode == Mode::Overcast || !orig) return;
    if (mode == Mode::Recorded) orig(lrp);
    else {
        bool const forced = mode == Mode::Rain || mode == Mode::Snow || mode == Mode::Thunder;
        auto const* fallback = forced && game::currentGuard(ctx) == guard
            ? findRainCapableBiome(mClientLevel.load(std::memory_order_acquire), a) : nullptr;
        visuals::RainBiomeScope scope{fallback};
        orig(lrp);
    }
    if (!weather || resolve() != weather) return;
    auto const [postDisable, postMode] = fogState();
    applyWeatherFog(guard, weather, a, postDisable, postMode);
}

void AndroidGameRuntime::onTheEndDimensionTick(void* dim) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<TheEndDimensionTickFn>(loadOrigPtr(mOrigTheEndDimensionTick));
    if (!orig) return;

    if (!mStopping.load(std::memory_order_acquire) && mReplayIsolationActive.load(std::memory_order_acquire)
        && mDetourAnchors.theEndDimensionDragonFightOff >= 0) {
        ScopedDragonFightSuppressor suppressor(dim, mDetourAnchors.theEndDimensionDragonFightOff);
        orig(dim);
        return;
    }

    orig(dim);
}

void AndroidGameRuntime::setHudVisibilityEnabled(bool enable) {
    mHudVisibilityEnabled.store(enable, std::memory_order_release);

    std::lock_guard lock(mHudVisibilityMutex);
    if (enable) {
        if (!mStopping.load(std::memory_order_acquire) && !mNameTagHooked.load(std::memory_order_acquire)) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
            AndroidGameAnchors anchorsCopy;
            bool               initialized = false;
            {
                std::lock_guard lifecycleLock(mLifecycleMutex);
                initialized = mInitialized;
                anchorsCopy = mDetourAnchors;
            }
            if (initialized && anchorsCopy.ardExtractRenderTextObjectsVa != 0 && mHookOwner) {
                if (installDetour(
                        anchorsCopy.ardExtractRenderTextObjectsVa,
                        anchorsCopy,
                        hookEntry<&extractRenderTextObjectsDetour>(),
                        mOrigExtractRenderTextObjects,
                        mHookOwner->extractRenderTextObjectsHook,
                        mNameTagHooked,
                        "ActorRenderDispatcher::extractRenderTextObjects"
                    )) {
                    playback::log::info(
                        game::activeContext(),
                        "AndroidGameRuntime: hooked ActorRenderDispatcher::extractRenderTextObjects"
                    );
                }
            }
#endif
        }
        {
            std::lock_guard nlock(mNativeUiCallbacksMutex);
            mHasLastHudSig = false;
            mLastHudSig    = 0;
        }
        return;
    }

    visuals::setHudHiddenForExport(false);
    {
        std::lock_guard nlock(mNativeUiCallbacksMutex);
        mHasLastHudSig = false;
        mLastHudSig    = 0;
    }
    if (mNameTagHooked.load(std::memory_order_acquire)) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) {
            mHookOwner->extractRenderTextObjectsHook.reset();
        }
#endif
        mNameTagHooked.store(false, std::memory_order_release);
    }
}

bool AndroidGameRuntime::isHudVisibilityEnabled() const noexcept {
    return mHudVisibilityEnabled.load(std::memory_order_acquire);
}

void AndroidGameRuntime::setRecordControlsEnabled(bool enable) noexcept {
    mRecordControlsEnabled.store(enable, std::memory_order_release);
    std::lock_guard nlock(mNativeUiCallbacksMutex);
    mHasLastHudSig = false;
    mLastHudSig    = 0;
}

bool AndroidGameRuntime::isRecordControlsEnabled() const noexcept {
    return mRecordControlsEnabled.load(std::memory_order_acquire);
}

void AndroidGameRuntime::beginOfflineRenderTime() {
    std::lock_guard lock(mOfflineRenderTimeMutex);
    if (!mOfflineRenderTimeState.begin(std::chrono::steady_clock::now())) {
        return;
    }

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    AndroidGameAnchors anchorsCopy;
    bool               initialized = false;
    {
        std::lock_guard lifecycleLock(mLifecycleMutex);
        initialized = mInitialized;
        anchorsCopy = mDetourAnchors;
    }
    if (initialized && !mStopping.load(std::memory_order_acquire) && mHookOwner) {
        if (!mScreenViewRenderHooked.load(std::memory_order_acquire) && anchorsCopy.screenViewRenderVa != 0
            && anchorsCopy.screenViewCurrentTimeOff >= 0) {
            if (!installDetour(
                    anchorsCopy.screenViewRenderVa,
                    anchorsCopy,
                    hookEntry<&screenViewRenderDetour>(),
                    mOrigScreenViewRender,
                    mHookOwner->screenViewRenderHook,
                    mScreenViewRenderHooked,
                    "ScreenView::render"
                )) {
                playback::log::warn(
                    game::activeContext(),
                    "Export timing of interface animations is unavailable; they follow the wall clock"
                );
            }
        }
    }
#endif
}

void AndroidGameRuntime::endOfflineRenderTime() {
    std::lock_guard lock(mOfflineRenderTimeMutex);
    if (!mOfflineRenderTimeState.end()) {
        return;
    }

    auto const& stats = mOfflineRenderTimeState.stats();
    playback::log::debug(
        game::activeContext(),
        "Android offline render time: screens={}, particles={}, uiFrame={}, advances={}, nativeFrames={}, "
        "expectedMs={:.1f}",
        mScreenViewRenderHooked.load(std::memory_order_acquire),
        mParticleEngineTickHooked.load(std::memory_order_acquire),
        stats.screenRenders,
        stats.advances,
        stats.nativeFrames,
        stats.expectedSeconds * 1000.0
    );

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (mHookOwner) {
        mHookOwner->screenViewRenderHook.reset();
    }
#endif
    mScreenViewRenderHooked.store(false, std::memory_order_release);
}

void AndroidGameRuntime::advanceOfflineRenderTime(
    exporting::OfflineRenderClockKind kind,
    float                             deltaTicks,
    bool                              firstRender
) {
    std::lock_guard lock(mOfflineRenderTimeMutex);
    (void)mOfflineRenderTimeState.advance(kind, deltaTicks, firstRender, std::chrono::steady_clock::now());
}

void AndroidGameRuntime::finishOfflineRenderTime() {
    std::lock_guard lock(mOfflineRenderTimeMutex);
    mOfflineRenderTimeState.finishRender();
}

void AndroidGameRuntime::advanceOfflineRenderTimeForNativeFrame() {
    std::lock_guard lock(mOfflineRenderTimeMutex);
    (void)mOfflineRenderTimeState.advanceForNativeFrame(std::chrono::steady_clock::now());
}

void AndroidGameRuntime::releaseOfflineRenderTimeHooks() {
    std::lock_guard lock(mOfflineRenderTimeMutex);
    (void)mOfflineRenderTimeState.end();
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (mHookOwner) {
        mHookOwner->screenViewRenderHook.reset();
        mHookOwner->particleEngineTickHook.reset();
    }
#endif
    mScreenViewRenderHooked.store(false, std::memory_order_release);
    mParticleEngineTickHooked.store(false, std::memory_order_release);
    presentationHooks.particle.store(false, std::memory_order_release);
}

void AndroidGameRuntime::onScreenViewRender(void* screen, void* uiRenderContext) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<ScreenViewRenderFn>(loadOrigPtr(mOrigScreenViewRender));
    if (!mStopping.load(std::memory_order_acquire) && screen != nullptr
        && mDetourAnchors.screenViewCurrentTimeOff >= 0) {
        std::optional<std::chrono::nanoseconds> step;
        {
            std::lock_guard lock(mOfflineRenderTimeMutex);
            step = mOfflineRenderTimeState.takeScreenStep(screen);
        }
        if (step) {
            auto const tp = std::chrono::steady_clock::now() - *step;
            static_assert(sizeof(tp) == 8 && std::is_trivially_copyable_v<decltype(tp)>);
            std::memcpy(reinterpret_cast<uint8_t*>(screen) + mDetourAnchors.screenViewCurrentTimeOff, &tp, sizeof(tp));
        }
    }
    if (orig) {
        orig(screen, uiRenderContext);
    }
}

void AndroidGameRuntime::onParticleEngineTick(void* engine, float deltaSeconds, bool paused) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<ParticleEngineTickFn>(loadOrigPtr(mOrigParticleEngineTick));
    bool const freeze = presentationHooks.pauseParticles && !isStopping() && isInWorld();
    if (freeze) {
        paused       = true;
        deltaSeconds = 0.f;
    }
    if (!mStopping.load(std::memory_order_acquire) && engine != nullptr
        && mDetourAnchors.particleEngineInitializedOff >= 0 && mDetourAnchors.particleEngineLastTickTimeOff >= 0) {
        std::optional<std::chrono::nanoseconds> step;
        {
            std::lock_guard lock(mOfflineRenderTimeMutex);
            step = mOfflineRenderTimeState.takeRenderSceneStep();
            if (freeze) step = std::chrono::nanoseconds::zero();
        }
        uint8_t initialized = 0;
        std::memcpy(
            &initialized,
            reinterpret_cast<uint8_t const*>(engine) + mDetourAnchors.particleEngineInitializedOff,
            sizeof(initialized)
        );
        if (initialized != 0) {
            auto* const lastTickPtr =
                reinterpret_cast<uint8_t*>(engine) + mDetourAnchors.particleEngineLastTickTimeOff;
            static_assert(
                sizeof(std::chrono::steady_clock::time_point) == 8
                && std::is_trivially_copyable_v<std::chrono::steady_clock::time_point>
            );
            if (step) {
                auto const tp = std::chrono::steady_clock::now() - *step;
                std::memcpy(lastTickPtr, &tp, sizeof(tp));
            } else if (!freeze && mReplayIsolationActive.load(std::memory_order_acquire)) {
                // First arg is frameAlpha (partial tick), not deltaSeconds; aging uses steady_clock::now() -
                // mLastTickTime. Clamp elapsed to 50ms (1 Bedrock tick) during replay to prevent low-FPS catch-up
                // bursts.
                auto const                            now = std::chrono::steady_clock::now();
                std::chrono::steady_clock::time_point prev{};
                std::memcpy(&prev, lastTickPtr, sizeof(prev));
                constexpr auto kMaxReplayElapsed = std::chrono::milliseconds(50);
                if (prev > now) {
                    std::memcpy(lastTickPtr, &now, sizeof(now));
                } else if (now - prev > kMaxReplayElapsed) {
                    auto const tp = now - kMaxReplayElapsed;
                    std::memcpy(lastTickPtr, &tp, sizeof(tp));
                }
            }
        }
    }
    if (orig) {
        orig(engine, deltaSeconds, paused);
    }
}

bool AndroidGameRuntime::setSolidSkyEnabled(bool enable) {
    std::lock_guard lock(mSolidSkyMutex);
    auto            resetHooks = [this] {
        mSolidSkyHooked.store(false, std::memory_order_release);
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) {
            mHookOwner->lrcRenderCloudsHook.reset();
            mHookOwner->lrcRenderSkyHook.reset();
            mHookOwner->sceneClearPassCreateHook.reset();
        }
#endif
        mLrcRenderCloudsHooked.store(false, std::memory_order_release);
        mLrcRenderSkyHooked.store(false, std::memory_order_release);
        mSceneClearPassCreateHooked.store(false, std::memory_order_release);
    };
    if (!enable) {
        resetHooks();
        resetWorldEnvFrameCaches();
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        auto& envHooks = envHookState();
        envHooks.rainBiomeHooked.store(false, std::memory_order_release);
        envHooks.rainBiomeHook.reset();
        envHooks.biomeGetTemperatureHook.reset();
        envHooks.biomeGetTemperatureHooked.store(false, std::memory_order_release);
#endif
        return true;
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    if (mSolidSkyHooked.load(std::memory_order_acquire) && isBiomeTemperatureHooked() && isRainBiomeHooked()) {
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

    if (!isBiomeTemperatureHooked()) {
        auto& envHooks = envHookState();
        bool const installed = anchorsCopy.biomeGetTemperatureVa != 0 && installDetour(
            anchorsCopy.biomeGetTemperatureVa,
            anchorsCopy,
            hookEntry<&biomeGetTemperatureDetour>(),
            envHooks.origBiomeGetTemperature,
            envHooks.biomeGetTemperatureHook,
            envHooks.biomeGetTemperatureHooked,
            "Biome::getTemperature"
        );
        envHooks.biomeGetTemperatureHooked.store(installed, std::memory_order_release);
        if (!installed) {
            playback::log::warn(game::activeContext(),
                "AndroidGameRuntime: Biome::getTemperature hook unavailable; full weather override disabled");
        }
    }

    if (!isRainBiomeHooked()) {
        auto& envHooks = envHookState();
        auto const& a = anchorsCopy;
        bool const direct = mc::stripTag(a.blockSourceGetBiomeVa) == mc::stripTag(a.biomeRegistryLookupByIdVa);
        bool const installed = a.levelGetBiomeRegistrySlot >= 0 && a.levelGetBiomeRegistrySlot < a.levelSlotCount
            && a.biomeRegistryVecOff >= 0 && a.biomeRainOff >= 0 && isCodePtrInImage(a.biomeRegistryLookupByIdVa, a)
            && isCodePtrInImage(a.blockSourceGetBiomeVa, a) && installDetour(
                a.blockSourceGetBiomeVa,
                a,
                direct ? hookEntry<&rainBiomeDetour<uint16_t>>() : hookEntry<&rainBiomeDetour<void const*>>(),
                envHooks.origRainBiome,
                envHooks.rainBiomeHook,
                envHooks.rainBiomeHooked,
                direct ? "BiomeRegistry::lookupById" : "BlockSource::getBiome"
            );
        envHooks.rainBiomeHooked.store(installed, std::memory_order_release);
        if (!installed) {
            playback::log::warn(game::activeContext(),
                "AndroidGameRuntime: rain biome hook unavailable; full weather override disabled");
        }
    }

    if (mSolidSkyHooked.load(std::memory_order_acquire)) return true;
    if (!anchorsCopy.hasSolidSkyHooks()) return false;

    if (installDetour(
            anchorsCopy.sceneClearPassCreateVa,
            anchorsCopy,
            hookEntry<&sceneClearPassCreateDetour>(),
            mOrigSceneClearPassCreate,
            mHookOwner->sceneClearPassCreateHook,
            mSceneClearPassCreateHooked,
            "SceneClearPass::create"
        )
        && installDetour(
            anchorsCopy.lrcRenderSkyVa,
            anchorsCopy,
            hookEntry<&lrcRenderSkyDetour>(),
            mOrigLrcRenderSky,
            mHookOwner->lrcRenderSkyHook,
            mLrcRenderSkyHooked,
            "LevelRendererCamera::renderSky"
        )
        && installDetour(
            anchorsCopy.lrcRenderCloudsVa,
            anchorsCopy,
            hookEntry<&lrcRenderCloudsDetour>(),
            mOrigLrcRenderClouds,
            mHookOwner->lrcRenderCloudsHook,
            mLrcRenderCloudsHooked,
            "LevelRendererCamera::renderClouds"
        )) {
        mSolidSkyHooked.store(true, std::memory_order_release);
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: hooked SceneClearPass::create, renderSky and renderClouds for solid sky"
        );
        return true;
    }
    resetHooks();
    return false;
#else
    playback::log::warn(
        game::activeContext(),
        "AndroidGameRuntime: solid sky hook unavailable without preloader hook backend"
    );
    return false;
#endif
}

bool AndroidGameRuntime::isSolidSkyHooked() const noexcept { return mSolidSkyHooked.load(std::memory_order_acquire); }

void* AndroidGameRuntime::onSceneClearPassCreate(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6) {
    DetourDepthGuard depthGuard(mActiveDetours);
    auto orig = reinterpret_cast<SceneClearPassCreateFn>(loadOrigPtr(mOrigSceneClearPassCreate));
    if (!orig) return nullptr;

    int32_t const nameArg    = mDetourAnchors.sceneClearPassNameArgIndex;
    void const*   name       = nullptr;
    void*         colorClear = nullptr;
    if (nameArg == 1) {
        name       = a1;
        colorClear = a3;
    } else if (nameArg == 3) {
        name       = a3;
        colorClear = a2;
    } else if (nameArg == 4) {
        name       = a4;
        colorClear = a1;
    } else {
        return orig(a0, a1, a2, a3, a4, a5, a6);
    }

    if (!mStopping.load(std::memory_order_acquire) && isSanePtr(colorClear) && isSanePtr(name)) {
        std::string_view const passName = viewMcLibcxxString(name);
        if (passName == "[ClearColorDepth][Scene]") {
            bool const active  = visuals::isReplayWorldEnvActive();
            bool const enabled = visuals::isReplaySolidSkyEnabled();
            if (active || enabled) {
                bool const hasDimension = isInWorld() && hasObservedLocalDimension();
                auto const dimensionId  = readLocalDimensionId();
                auto const res          = visuals::evaluateReplaySolidSky({
                             .active             = active,
                             .solidSkyEnabled    = enabled,
                             .rendererSupported  = visuals::isReplaySolidSkyRendererSupported(),
                             .hasDimension       = hasDimension,
                             .dimensionId        = dimensionId,
                             .isEndDimensionView = dimensionId == 2,
                             .cameraUnderLiquid  = sCameraUnderLiquid.load(std::memory_order_acquire),
                });
                visuals::recordReplaySolidSkyEvaluation(res.apply, res.reason);
                if (res.apply && nameArg == 4) {
                    struct ClearParams {
                        float   rgba[4];
                        uint8_t tail[8];
                    };
                    static_assert(sizeof(ClearParams) == 24);
                    alignas(16) ClearParams copy;
                    if (readProcessMemory(mc::stripTag(a1), sizeof(copy), &copy)) {
                        uint32_t const rgba = visuals::solidSkyClearRgba();
                        for (int i = 0; i < 4; ++i) {
                            copy.rgba[i] = ((rgba >> (24 - 8 * i)) & 0xFFu) / 255.0f;
                        }
                        return orig(a0, &copy, a2, a3, a4, a5, a6);
                    }
                } else if (res.apply) {
                    writeField<uint32_t>(colorClear, 8, visuals::solidSkyClearRgba());
                }
            }
        }
    }

    return orig(a0, a1, a2, a3, a4, a5, a6);
}

void AndroidGameRuntime::onLrcRenderSky(void* arg0, void* arg1, void* arg2, void* arg3) {
    DetourDepthGuard depthGuard(mActiveDetours);
    if (!mStopping.load(std::memory_order_acquire) && visuals::isReplaySolidSkyApplied()) {
        return;
    }
    auto orig = reinterpret_cast<LrcRenderSkyFn>(loadOrigPtr(mOrigLrcRenderSky));
    if (orig) orig(arg0, arg1, arg2, arg3);
}

void AndroidGameRuntime::onLrcRenderClouds(void* closure) {
    DetourDepthGuard depthGuard(mActiveDetours);
    if (!mStopping.load(std::memory_order_acquire) && visuals::isReplaySolidSkyApplied()) {
        return;
    }
    auto orig = reinterpret_cast<LrcRenderCloudsFn>(loadOrigPtr(mOrigLrcRenderClouds));
    if (orig) orig(closure);
}

bool AndroidGameRuntime::clearReplayParticlesOnGameThread() noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    void* const ci = mClientInstance.load(std::memory_order_acquire);
    if (!isSanePtr(ci)) {
        return false;
    }
    AndroidGameAnchors const& a  = mDetourAnchors;
    void* const               lr = getLevelRendererPtr(ci, a);
    if (!isSanePtr(lr)) {
        return false;
    }
    bool cleared = false;
    if (a.lrParticleEngineOff >= 0 && isCodePtrInImage(a.particleEngineClearVa, a)) {
        void* const pe = readField<void*>(lr, a.lrParticleEngineOff);
        if (isSanePtr(pe)) {
            reinterpret_cast<ParticleClearFn>(mc::stripTag(a.particleEngineClearVa))(pe);
            cleared = true;
        }
    }
    if (a.lrParticleSystemEngineOff >= 0 && isCodePtrInImage(a.particleSystemEngineClearVa, a)) {
        void* const pse = readField<void*>(lr, a.lrParticleSystemEngineOff);
        if (isSanePtr(pse)) {
            reinterpret_cast<ParticleClearFn>(mc::stripTag(a.particleSystemEngineClearVa))(pse);
            cleared = true;
        }
    }
    return cleared;
}

} // namespace playback::platform::android
