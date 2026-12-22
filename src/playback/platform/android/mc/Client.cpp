#include "playback/platform/android/mc/RuntimeInternal.h"

#include "playback/audio/AudioHooks.h"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/PreviewFramePolicy.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayPlaybackClock.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/platform/android/audio/AndroidAudioHooks.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/state/EditorContext.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#if defined(__ANDROID__)
#include <dlfcn.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future>
#include <limits>
#include <memory>
#include <new>
#include <shared_mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

namespace playback::platform::android::detail {

void                  storePacketRead(void const* pkt, ReadPacketCapture read);
thread_local bool     gDrivingFmodNrtUpdate = false;
thread_local unsigned gLeaseDepth{};

RuntimeDispatch& gDispatch = *new RuntimeDispatch;

float rayDistance(game::Vec3 a, game::Vec3 b) noexcept {
    float const dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

[[nodiscard]] bool isValidVtable(uintptr_t va, AndroidGameAnchors const& a) noexcept {
    uintptr_t const ptr = mc::stripTag(va);
    if (!isSaneAddr(ptr) || ptr % alignof(void*) != 0) return false;
    return !a.imageSize || (ptr >= mc::stripTag(a.loadBias) && ptr - mc::stripTag(a.loadBias) < a.imageSize);
}

[[nodiscard]] bool readProcessMemory(uintptr_t address, size_t bytes, void* out) noexcept {
    if (out == nullptr || bytes == 0 || address < 0x10000ULL) return false;
    if (address > std::numeric_limits<uintptr_t>::max() - bytes) return false;
#if defined(__ANDROID__)
    iovec const   local{out, bytes};
    iovec const   remote{reinterpret_cast<void*>(address), bytes};
    ssize_t const got = ::process_vm_readv(::getpid(), &local, 1u, &remote, 1u, 0u);
    return got == static_cast<ssize_t>(bytes);
#else
    (void)address;
    (void)bytes;
    (void)out;
    return false;
#endif
}

[[nodiscard]] uintptr_t
resolveInstanceVtableFn(void const* obj, int slot, uintptr_t fallbackVa, AndroidGameAnchors const& a) noexcept {
    if (slot >= 0 && isSanePtr(obj)) {
        auto const vt = readField<uintptr_t>(obj, 0);
        if (isSaneAddr(vt)) {
            auto const fn = readField<uintptr_t>(
                reinterpret_cast<void const*>(mc::stripTag(vt)),
                static_cast<size_t>(slot) * sizeof(uintptr_t)
            );
            if (isCodePtrInImage(fn, a)) return mc::stripTag(fn);
        }
    }
    return isCodePtrInImage(fallbackVa, a) ? mc::stripTag(fallbackVa) : 0;
}

[[nodiscard]] void* resolveMinecraftNewFn() noexcept {
#if defined(__ANDROID__)
    if (void* handle = ::dlopen("libminecraftpe.so", RTLD_NOLOAD | RTLD_NOW)) {
        void* sym = ::dlsym(handle, "_Znwm");
        ::dlclose(handle);
        if (sym) return sym;
    }

    return ::dlsym(RTLD_DEFAULT, "_Znwm");
#else
    return reinterpret_cast<void*>(static_cast<void* (*)(std::size_t)>(&::operator new));
#endif
}

[[nodiscard]] void* resolveMinecraftDeleteFn() noexcept {
#if defined(__ANDROID__)
    void* sym = nullptr;
    if (void* handle = ::dlopen("libminecraftpe.so", RTLD_NOLOAD | RTLD_NOW)) {
        sym = ::dlsym(handle, "_ZdlPv");
        ::dlclose(handle);
    }

    if (!sym) {
        sym = ::dlsym(RTLD_DEFAULT, "_ZdlPv");
    }
    if (sym) {
        return sym;
    }
#endif
    return reinterpret_cast<void*>(&std::free);
}

[[nodiscard]] uintptr_t resolveCiGetSceneStackVa(AndroidGameAnchors const& anchors) noexcept {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (!isCodePtrInImage(anchors.ciIsInGameVa, anchors) || !isSaneAddr(anchors.vtableClientInstance)
        || anchors.ciSlotCount <= 0 || anchors.textStart == 0 || anchors.textEnd <= anchors.textStart) {
        return 0;
    }


    constexpr size_t kMaxInspectInsns = 64u;
    uintptr_t const  fnStart          = mc::stripTag(anchors.ciIsInGameVa);
    uintptr_t const  textEnd          = mc::stripTag(anchors.textEnd);
    if (fnStart + kMaxInspectInsns * 4u > textEnd) {
        return 0;
    }

    auto const* insns = reinterpret_cast<uint32_t const*>(fnStart);
    for (size_t k = 1u; k < kMaxInspectInsns; ++k) {
        // Match ARM64 BLR Xn: 11010110 00111111 000000nn nnn00000
        if ((insns[k] & 0xFFFFFC1Fu) != 0xD63F0000u) continue;
        uint32_t const blrRn = (insns[k] >> 5) & 0x1Fu;
        size_t const   jMin  = (k > 5u) ? (k - 5u) : 0u;
        for (size_t j = k; j-- > jMin;) {
            // Match ARM64 LDR Xt, [Xn, #uimm]: 11111001 01iiiiii iiiiiinn nnnttttt
            if ((insns[j] & 0xFFC00000u) == 0xF9400000u) {
                uint32_t const rt = insns[j] & 0x1Fu;
                if (rt == blrRn) {
                    int32_t const voff = static_cast<int32_t>(((insns[j] >> 10) & 0xFFFu) * 8u);
                    int const     slot = voff / 8;
                    if (voff > 0 && slot >= 0 && slot < anchors.ciSlotCount) {
                        uintptr_t const vt = mc::stripTag(anchors.vtableClientInstance);
                        uintptr_t const fn = readField<uintptr_t>(reinterpret_cast<void const*>(vt), voff);
                        if (isCodePtrInImage(fn, anchors)) {
                            return fn;
                        }
                    }
                }
                break;
            }
        }
    }
#else
    (void)anchors;
#endif
    return 0;
}

[[nodiscard]] int32_t resolveCiSceneStackOff(AndroidGameAnchors const& anchors) noexcept {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    uintptr_t const getSsVa = resolveCiGetSceneStackVa(anchors);
    if (!isCodePtrInImage(getSsVa, anchors) || anchors.textEnd <= anchors.textStart) {
        return -1;
    }


    constexpr size_t kMaxGetterInsns = 16u;
    uintptr_t const  fnStart         = mc::stripTag(getSsVa);
    uintptr_t const  textEnd         = mc::stripTag(anchors.textEnd);
    if (fnStart + kMaxGetterInsns * 4u > textEnd) {
        return -1;
    }

    // ClientInstance::getSceneStack() loads raw SceneStack* directly via LDR X*, [X0, #uimm].
    auto const* insns = reinterpret_cast<uint32_t const*>(fnStart);
    for (size_t k = 0; k < kMaxGetterInsns; ++k) {
        if ((insns[k] & 0xFFC00000u) == 0xF9400000u) {
            uint32_t const rn  = (insns[k] >> 5) & 0x1Fu;
            int32_t const  off = static_cast<int32_t>(((insns[k] >> 10) & 0xFFFu) * 8u);
            if (rn == 0u && off >= 0x100 && off <= 0x2000) {
                return off;
            }
        }
    }
#else
    (void)anchors;
#endif
    return -1;
}

[[nodiscard]] std::string_view viewMcLibcxxString(void const* ptr) noexcept {
    if (!isSanePtr(ptr)) {
        return {};
    }

    uint64_t words[3]{};
    static_assert(sizeof(words) == sizeof(McLibcxxString), "McLibcxxString words size mismatch");
    std::memcpy(words, ptr, sizeof(words));
    if ((words[0] & 1ULL) == 0ULL) {
        size_t const len = std::min<size_t>(static_cast<size_t>((words[0] & 0xFFULL) >> 1u), 22u);
        return std::string_view(static_cast<char const*>(ptr) + 1, len);
    }
    size_t const len     = static_cast<size_t>(words[1]);
    uintptr_t    rawAddr = static_cast<uintptr_t>(words[2]);
    if (!isSaneAddr(rawAddr)) {
        return {};
    }
    return std::string_view(reinterpret_cast<char const*>(rawAddr), std::min<size_t>(len, 4096u));
}

[[nodiscard]] std::string decodeAndFreeMcString(McLibcxxString& raw, void* deleteFnPtr) {
    if ((raw.words[0] & 1ULL) == 0ULL) {
        size_t const len = std::min<size_t>(static_cast<size_t>((raw.words[0] & 0xFFULL) >> 1u), 22u);
        auto const*  buf = reinterpret_cast<char const*>(raw.words) + 1;
        return std::string(buf, len);
    }


    size_t const len     = static_cast<size_t>(raw.words[1]);
    uintptr_t    rawAddr = static_cast<uintptr_t>(raw.words[2]);
    std::string  out;
    if (isSaneAddr(rawAddr)) {
        auto const*  ptr     = reinterpret_cast<char const*>(rawAddr);
        size_t const safeLen = std::min<size_t>(len, 4096u);
        out.assign(ptr, safeLen);
        if (deleteFnPtr != nullptr) {
            reinterpret_cast<DeleteVoidFn>(deleteFnPtr)(reinterpret_cast<void*>(rawAddr));
        }
    }
    raw.words[0] = 0;
    raw.words[1] = 0;
    raw.words[2] = 0;
    return out;
}

[[nodiscard]] std::string extractAndFreeMcPacketBuffer(McLibcxxString& raw, void* deleteFnPtr, bool* outOversized) {
    if (outOversized) {
        *outOversized = false;
    }

    if ((raw.words[0] & 1ULL) == 0ULL) {
        size_t const len = std::min<size_t>(static_cast<size_t>((raw.words[0] & 0xFFULL) >> 1u), 22u);
        auto const*  buf = reinterpret_cast<char const*>(raw.words) + 1;
        std::string  out(buf, len);
        raw.words[0] = 0;
        raw.words[1] = 0;
        raw.words[2] = 0;
        return out;
    }

    size_t const len     = static_cast<size_t>(raw.words[1]);
    uintptr_t    rawAddr = static_cast<uintptr_t>(raw.words[2]);
    std::string  out;
    bool const   oversized = len > kMaxSerializedPacketBytes;
    if (outOversized) {
        *outOversized = oversized;
    }
    if (isSaneAddr(rawAddr)) {
        if (!oversized) {
            out.assign(reinterpret_cast<char const*>(rawAddr), len);
        }
        if (deleteFnPtr != nullptr) {
            reinterpret_cast<DeleteVoidFn>(deleteFnPtr)(reinterpret_cast<void*>(rawAddr));
        }
    }
    raw.words[0] = 0;
    raw.words[1] = 0;
    raw.words[2] = 0;
    return out;
}

void releaseMcSharedPtr(AndroidGameRuntime::RawSharedPtr& sp) noexcept {
    void* cntrl = sp.cntrl;
    sp.ptr      = nullptr;
    sp.cntrl    = nullptr;
    if (!isSanePtr(cntrl)) {
        return;
    }


    auto* sharedOwners = reinterpret_cast<int64_t*>(static_cast<uint8_t*>(cntrl) + 8);
    if (__atomic_sub_fetch(sharedOwners, int64_t{1}, __ATOMIC_ACQ_REL) == int64_t{-1}) {
        uintptr_t const vt = readField<uintptr_t>(cntrl, 0);
        if (!isSaneAddr(vt)) {
            return;
        }
        auto const*     vtable           = reinterpret_cast<uintptr_t const*>(mc::stripTag(vt));
        uintptr_t const onZeroShared     = vtable[2];
        uintptr_t const onZeroSharedWeak = vtable[3];
        using ControlBlockVoidFn         = void (*)(void*);

        if (isSaneAddr(onZeroShared)) {
            reinterpret_cast<ControlBlockVoidFn>(mc::stripTag(onZeroShared))(cntrl);
        }
        auto* weakOwners = reinterpret_cast<int64_t*>(static_cast<uint8_t*>(cntrl) + 16);
        if (__atomic_load_n(weakOwners, __ATOMIC_ACQUIRE) == int64_t{0}
            || __atomic_sub_fetch(weakOwners, int64_t{1}, __ATOMIC_ACQ_REL) == int64_t{-1}) {
            if (isSaneAddr(onZeroSharedWeak)) {
                reinterpret_cast<ControlBlockVoidFn>(mc::stripTag(onZeroSharedWeak))(cntrl);
            }
        }
    }
}

[[nodiscard]] int getPacketId(void const* pkt, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(pkt) || a.packetGetIdSlot < 0) {
        return -1;
    }

    uintptr_t const pktVt = readField<uintptr_t>(pkt, 0);
    if (!isSaneAddr(pktVt)) {
        return -1;
    }
    uintptr_t const getIdFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(pktVt)), a.packetGetIdSlot * 8);
    if (!isCodePtrInImage(getIdFnVa, a)) {
        return -1;
    }
    return reinterpret_cast<PacketGetIdFn>(mc::stripTag(getIdFnVa))(pkt);
}

[[nodiscard]] std::optional<uint32_t>
getPacketSerializationMode(void const* pkt, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(pkt) || a.packetGetSerializationModeSlot < 0) {
        return std::nullopt;
    }

    uintptr_t const pktVt = readField<uintptr_t>(pkt, 0);
    if (!isSaneAddr(pktVt)) {
        return std::nullopt;
    }
    uintptr_t const getModeFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(pktVt)), a.packetGetSerializationModeSlot * 8);
    if (!isCodePtrInImage(getModeFnVa, a)) {
        return std::nullopt;
    }
    return reinterpret_cast<PacketGetSerializationModeFn>(mc::stripTag(getModeFnVa))(pkt);
}

[[nodiscard]] std::string
serializePacket(void const* pkt, AndroidGameAnchors const& a, void* deleteFnPtr, bool* outOversized) {
    if (outOversized) {
        *outOversized = false;
    }

    if (!isSanePtr(pkt) || a.packetWriteSlot < 0 || !isSaneAddr(a.vtableBinaryStream)) {
        return {};
    }
    uintptr_t const pktVt = readField<uintptr_t>(pkt, 0);
    if (!isSaneAddr(pktVt)) {
        return {};
    }
    uintptr_t const writeFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(pktVt)), a.packetWriteSlot * 8);
    if (!isCodePtrInImage(writeFnVa, a)) {
        return {};
    }

    McBinaryStream bs{};
    bs.vptr           = mc::stripTag(a.vtableBinaryStream);
    bs.mView          = {};
    bs.mReadPointer   = 0;
    bs.mHasOverflowed = false;
    bs.mBuffer        = &bs.mOwnedBuffer;

    reinterpret_cast<PacketWriteFn>(mc::stripTag(writeFnVa))(pkt, &bs);
    return extractAndFreeMcPacketBuffer(bs.mOwnedBuffer, deleteFnPtr, outOversized);
}

void warnOversizedPacket(uint16_t packetId) {
    static std::atomic<uint64_t> skipped{0};
    uint64_t const               count = skipped.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (count <= 8u || (count % 100u) == 0u) {
        {
            game::system::log(
                game::activeContext(),
                game::LogLevel::Warn,
                "AndroidGameRuntime: skipped oversized serialized packet id=" + std::to_string(packetId)
                    + " limit=" + std::to_string(kMaxSerializedPacketBytes) + " count=" + std::to_string(count)
            );
        }
    }
}

[[nodiscard]] void* getMinecraftGamePtr(void* ci, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(ci)) {
        return nullptr;
    }

    void* mg = nullptr;
    if (a.ciMinecraftGameOff >= 0) {
        mg = readField<void*>(ci, a.ciMinecraftGameOff);
    }
    if (!isSanePtr(mg) && isCodePtrInImage(a.ciGetMinecraftGameVa, a)) {
        mg = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetMinecraftGameVa))(ci);
    }
    return isSanePtr(mg) ? mg : nullptr;
}

[[nodiscard]] void* getLevelRendererPtr(void* ci, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(ci)) {
        return nullptr;
    }

    void* lr = nullptr;
    if (a.ciLevelRendererOff >= 0) {
        lr = readField<void*>(ci, a.ciLevelRendererOff);
    }
    if (!isSanePtr(lr) && isCodePtrInImage(a.ciGetLevelRendererVa, a)) {
        lr = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelRendererVa))(ci);
    }
    return isSanePtr(lr) ? lr : nullptr;
}

[[nodiscard]] bool hasLocalServerInstance(void* mg, AndroidGameAnchors const& a) noexcept {
    return isCodePtrInImage(a.mgGetServerInstanceVa, a)
        && isSanePtr(reinterpret_cast<MgPtrFn>(mc::stripTag(a.mgGetServerInstanceVa))(mg));
}

[[nodiscard]] bool reportsInServer(void* mg, AndroidGameAnchors const& a) noexcept {
    if (isCodePtrInImage(a.mgIsInServerVa, a) && reinterpret_cast<MgBoolFn>(mc::stripTag(a.mgIsInServerVa))(mg)) {
        return true;
    }

    if (a.mgGameServerStartupOff < 0 || !isCodePtrInImage(a.igssIsInServerVa, a)) return false;
    void* igss = reinterpret_cast<uint8_t*>(mg) + a.mgGameServerStartupOff;
    return reinterpret_cast<MgBoolFn>(mc::stripTag(a.igssIsInServerVa))(igss);
}

[[nodiscard]] bool isRemoteServerActive(void* mg, AndroidGameAnchors const& a) noexcept {
    // A hosted world is local even if an Android isInServer anchor also reports it as connected.
    return isSanePtr(mg) && !hasLocalServerInstance(mg, a) && reportsInServer(mg, a);
}

[[nodiscard]] bool subChunkBlockResetImpl(
    uintptr_t                 fnVa,
    AndroidGameAnchors const& a,
    void*                     subChunk,
    void const*               block,
    bool                      resetBlockLight,
    bool                      resetSkyLight
) noexcept {
    if (!isSanePtr(subChunk) || !isSanePtr(block) || !isCodePtrInImage(fnVa, a)) {
        return false;
    }

    reinterpret_cast<SubChunkBlockResetFn>(mc::stripTag(fnVa))(subChunk, block, resetBlockLight, resetSkyLight);
    return true;
}

bool clientInstanceUpdateDetour(void* ci, bool a, bool b) {
    return AndroidGameRuntime::instance().onClientInstanceUpdate(ci, a, b);
}

void levelTickDetour(void* level) { AndroidGameRuntime::instance().onLevelTick(level); }

void serverLevelSubTickDetour(void* serverLevel) { AndroidGameRuntime::instance().onServerLevelSubTick(serverLevel); }

void loopbackSendDetour(void* sender, void* packet) { AndroidGameRuntime::instance().onLoopbackSend(sender, packet); }

uint32_t minecraftScreenControllerTickDetour(void* controller) {
    return AndroidGameRuntime::instance().onMinecraftScreenControllerTick(controller);
}

uint32_t startMenuScreenControllerTickDetour(void* controller) {
    return AndroidGameRuntime::instance().onStartMenuScreenControllerTick(controller);
}

AndroidGameRuntime::RawSharedPtr createPacketDetour(int packetId) {
    return AndroidGameRuntime::instance().onCreatePacket(packetId);
}

bool optionsGetHideHudDetour(void* self) { return AndroidGameRuntime::instance().onOptionsGetHideHud(self); }

uint32_t screenControllerHandleEventDetour(void* ctrl, void* screenEvent) {
    return AndroidGameRuntime::instance().onScreenControllerHandleEvent(ctrl, screenEvent);
}

bool screenControllerBind4Detour(
    void*       ctrl,
    void const* bindingName,
    uint32_t    bindingHash,
    void const* bindingNameOverride,
    void*       bag
) {
    return AndroidGameRuntime::instance()
        .onScreenControllerBind4(ctrl, bindingName, bindingHash, bindingNameOverride, bag);
}

uint32_t hudScreenControllerTickDetour(void* ctrl) {
    return AndroidGameRuntime::instance().onHudScreenControllerTick(ctrl);
}

void lrcCameraPosUpdaterDetour(void* lrc, void* camState) {
    AndroidGameRuntime::instance().onLrcCameraPosUpdater(lrc, camState);
}

float lrpGetFovDetour(void* lrp, float alpha, bool applyEffects) {
    return AndroidGameRuntime::instance().onLrpGetFov(lrp, alpha, applyEffects);
}

float dimensionGetTimeOfDayDetour(void* dim, int32_t time, float alpha) {
    auto& rt = AndroidGameRuntime::instance();
    if (rt.isOnGameThread() && rt.isInWorld() && !rt.isStopping()) {
        auto& c = game::activeContext();
        std::lock_guard lock(c.mutex);
        if (c.observed.session == rt.worldSessionId()) c.observed.time = time;
    }
    return AndroidGameRuntime::instance().onDimensionGetTimeOfDay(dim, time, alpha);
}

void lrpTickRainDetour(void* lrp) { AndroidGameRuntime::instance().onLrpTickRain(lrp); }

void theEndDimensionTickDetour(void* dim) { AndroidGameRuntime::instance().onTheEndDimensionTick(dim); }

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
AndroidGameRuntime::RawOpaqueVector extractRenderTextObjectsDetour(
    void*                        self,
    void*                        font,
    void*                        tessellator,
    void*                        actor,
    void const*                  str,
    AndroidGameRuntime::RawVec3  camTargetPos,
    float                        a,
    AndroidGameRuntime::RawColor color
) {
    return AndroidGameRuntime::instance()
        .onExtractRenderTextObjects(self, font, tessellator, actor, str, camTargetPos, a, color);
}

void screenViewRenderDetour(void* screen, void* uiRenderContext) {
    AndroidGameRuntime::instance().onScreenViewRender(screen, uiRenderContext);
}

void particleEngineTickDetour(void* engine, float deltaSeconds, bool paused) {
    AndroidGameRuntime::instance().onParticleEngineTick(engine, deltaSeconds, paused);
}

// AAPCS64 assigns general-purpose and floating-point arguments independently. Keep
// both banks live through RuntimeEntry's lease acquisition and the visibility check.
template <size_t Index>
void particleRenderDetour(
    void* x0, void* x1, void* x2, void* x3, void* x4, void* x5, void* x6, void* x7,
    double d0, double d1, double d2, double d3, double d4, double d5, double d6, double d7
) {
    auto& hooks = presentationHooks;
    if (hooks.particleRenderHooked && AndroidGameRuntime::instance().areReplayParticlesHidden()) return;
    auto orig = reinterpret_cast<decltype(&particleRenderDetour<Index>)>(loadOrigPtr(hooks.particleRenderOriginal[Index]));
    if (orig) orig(x0, x1, x2, x3, x4, x5, x6, x7, d0, d1, d2, d3, d4, d5, d6, d7);
}

void* sceneClearPassCreateDetour(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6) {
    return AndroidGameRuntime::instance().onSceneClearPassCreate(a0, a1, a2, a3, a4, a5, a6);
}

void lrcRenderSkyDetour(void* arg0, void* arg1, void* arg2, void* arg3) {
    AndroidGameRuntime::instance().onLrcRenderSky(arg0, arg1, arg2, arg3);
}

void lrcRenderCloudsDetour(void* closure) { AndroidGameRuntime::instance().onLrcRenderClouds(closure); }

void mcUpdateGraphicsDetour(void* mg, void const* ci, void const* timer) {
    AndroidGameRuntime::instance().onMcUpdateGraphics(mg, ci, timer);
}

void gameRendererRenderCurrentFrameDetour(void* gr, float partialTick) {
    AndroidGameRuntime::instance().onGameRendererRenderCurrentFrame(gr, partialTick);
}

void clientInstanceOnTickDetour(void* ci, int nTick, int maxTick) {
    AndroidGameRuntime::instance().onClientInstanceOnTick(ci, nTick, maxTick);
}

void timerAdvanceTimeDetour(void* timer, float maxDelta, bool isSim) {
    AndroidGameRuntime::instance().onTimerAdvanceTime(timer, maxDelta, isSim);
}

uintptr_t renderChunkEndRebuildDetour(
    void*     renderChunkShared,
    uintptr_t a1,
    uintptr_t a2,
    uintptr_t a3,
    uintptr_t a4,
    uintptr_t a5,
    uintptr_t a6,
    uintptr_t a7
) {
    return AndroidGameRuntime::instance().onRenderChunkEndRebuild(renderChunkShared, a1, a2, a3, a4, a5, a6, a7);
}

void ssfUpdateDetour(void* ssf, float dt) { AndroidGameRuntime::instance().onSsfUpdate(ssf, dt); }

bool ssfLoadFromMemoryDetour(void* ssf, void const* corePath, char const* data, uint64_t size) {
    return AndroidGameRuntime::instance().onSsfLoadFromMemory(ssf, corePath, data, size);
}

uint64_t ssfPlayAtDetour(
    void* ssf, void const* soundPath, void const* soundEvent, void const* eventName, uint64_t soundHandle,
    float x, float y, float z, float volume, float pitch, bool is3D, float minDistance, float maxDistance,
    bool useLegacyMaxDistance, bool isTTS, SsfServerSoundHandleOpt serverSoundHandle, int32_t loopCount,
    float volumeBase
) {
    return AndroidGameRuntime::instance().onSsfPlayAt(
        ssf, soundPath, soundEvent, eventName, soundHandle, x, y, z, volume, pitch, is3D, minDistance, maxDistance,
        useLegacyMaxDistance, isTTS, serverSoundHandle, loopCount, volumeBase
    );
}

int ssfUpdateThunkDetour(void* ssf) { return AndroidGameRuntime::instance().onSsfUpdateThunk(ssf); }

uintptr_t ssfStreamPauseDetour(void* ssf, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    return AndroidGameRuntime::instance().onSsfStreamPause(ssf, a1, a2, a3);
}

void actorRenderDispatcherRender6Detour(
    void*       self,
    void*       ctx,
    void*       actor,
    void const* cameraTargetPos,
    void const* pos,
    void const* rot,
    bool        ignoreLighting
) {
    AndroidGameRuntime::instance()
        .onActorRenderDispatcherRender6(self, ctx, actor, cameraTargetPos, pos, rot, ignoreLighting);
}

void actorRenderDispatcherRender5Detour(
    void*       self,
    void*       ctx,
    void*       actor,
    void const* pos,
    void const* rot,
    bool        ignoreLighting
) {
    AndroidGameRuntime::instance().onActorRenderDispatcherRender5(self, ctx, actor, pos, rot, ignoreLighting);
}

void actorRenderDispatcherRender3Detour(void* self, void* ctx, void* actor, bool ignoreLighting) {
    AndroidGameRuntime::instance().onActorRenderDispatcherRender3(self, ctx, actor, ignoreLighting);
}

std::array<HookEntry, AndroidGameRuntime::kMaxContainerKeepOpenHooks> const kContainerIsStillValidTrampolines =
    makeContainerIsStillValidTrampolines(std::make_index_sequence<AndroidGameRuntime::kMaxContainerKeepOpenHooks>{});
#endif

void proxyDispatcherDtor(void*) noexcept {}

void proxyDispatcherHandle(
    void const*                       dispatcher,
    void const*                       netId,
    void*                             callback,
    AndroidGameRuntime::RawSharedPtr* pktSp
) {
    AndroidGameRuntime::instance().onProxyHandle(dispatcher, netId, callback, pktSp);
}

alignas(8) void const* const kProxyDispatcherVtable[4] = {
    reinterpret_cast<void const*>(&proxyDispatcherDtor),
    reinterpret_cast<void const*>(&proxyDispatcherDtor),
    reinterpret_cast<void const*>(&proxyDispatcherHandle),
    nullptr,
};

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
bool installDetour(
    uintptr_t                 targetVa,
    AndroidGameAnchors const& anchors,
    HookEntry                 detourFn,
    void*&                    origSlot,
    HookHandle&               hookSlot,
    std::atomic<bool>&        hookedFlag,
    std::string_view          name
) {
    if (!isCodePtrInImage(targetVa, anchors)) {
        playback::log::warn(game::activeContext(), "AndroidGameRuntime: {} anchor unresolved; hook skipped", name);
        return false;
    }

    if (hookSlot.install(
            reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(targetVa)),
            detourFn,
            &origSlot,
            pl::memory::HookPriority::Normal
        )) {
        hookedFlag.store(true, std::memory_order_release);
        return true;
    }
    playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook {}", name);
    return false;
}

#endif

} // namespace playback::platform::android::detail

namespace playback::platform::android {

using namespace detail;

bool AndroidGameRuntime::HookOwner::tryUnhook() {
    std::unique_lock lock(gDispatch.mutex);
    if (!gDispatch.admitting.exchange(false)) return false;
    bool ok = !gLeaseDepth
           && gDispatch.changed.wait_for(lock, std::chrono::milliseconds(1000), [] { return gDispatch.leases == 0; });
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    bool const drained = ok;
    for (auto* hook = gDispatch.installed; hook;) {
        auto* next                         = hook->next;
        hook->entry.route->dormantOriginal = hook->original;
        if (drained && !hook->tryUnhook()) ok = false;
        hook = next;
    }
#endif
    gDispatch.admitting = true;
    gDispatch.changed.notify_all();
    return ok;
}

ProxyPacketVtable const* AndroidGameRuntime::ProxyRegistry::fromSlots(uintptr_t vt) noexcept {
    auto const* proxy = reinterpret_cast<ProxyPacketVtable const*>(vt - offsetof(ProxyPacketVtable, slots));
    return proxy->magic == ProxyPacketVtable::kMagic ? proxy : nullptr;
}

RawResult AndroidGameRuntime::ProxyRegistry::proxyPacketReadWithCtx(void* pkt, void* robs, void const* ctx) {
    auto const* proxy = fromSlots(mc::stripTag(readField<uintptr_t>(pkt, 0)));
    if (proxy) writeField(pkt, 0, proxy->origVtable);

    auto&            runtime = AndroidGameRuntime::instance();
    DetourDepthGuard guard(runtime.mActiveDetours);
    auto const*      stream  = static_cast<McReadOnlyBinaryStream const*>(robs);
    size_t           begin   = 0;
    bool             capture = proxy && !runtime.mStopping.load(std::memory_order_acquire) && isSanePtr(stream);
    if (capture && !runtime.mRecordingPacketsActive.load(std::memory_order_acquire)) {
        namespace ids = core::protocol::PacketIds;
        int const id  = getPacketId(pkt, runtime.mDetourAnchors);
        capture       = id == ids::StartGame || id == ids::ItemRegistryPacket || id == ids::DimensionDataPacket
               || id == ids::FullChunkData || id == ids::SubChunkPacket;
    }
    if (capture) {
        begin   = stream->mReadPointer;
        capture = stream->mView.data() && begin <= stream->mView.size();
    }

    // Keep a single result object so the original reader constructs directly in the caller's x8 buffer.
    PacketReadWithCtxFn const origFn =
        proxy ? proxy->origReadWithCtxFn : +[](void*, void*, void const*) { return RawResult{}; };
    RawResult         res = origFn(pkt, robs, ctx);
    ReadPacketCapture read;
    bool const        decoded = proxy && (res.bytes[0x40] & 1u) != 0u;
    if (decoded && capture && !stream->mHasOverflowed && stream->mView.data() && stream->mReadPointer >= begin
        && stream->mReadPointer <= stream->mView.size()) {
        size_t const len = stream->mReadPointer - begin;
        read.oversized   = len > kMaxSerializedPacketBytes;
        if (!read.oversized) read.bytes.assign(stream->mView.data() + begin, len);
        read.valid = true;
    } else if (decoded) {
        // Recording can start between read and handle, after decoding consumed recipe state.
        read.decodedWithoutCapture = true;
    }
    detail::storePacketRead(pkt, std::move(read));
    return res;
}

// Runtime lifecycle and callbacks

AndroidGameRuntime& AndroidGameRuntime::instance() {
    // Explicit shutdown owns teardown. Static destruction cannot veto member destruction
    // on a drain timeout, and outstanding packets can still reference the proxy registry.
    static auto& runtime = *new AndroidGameRuntime;
    return runtime;
}

AndroidGameRuntime::AndroidGameRuntime()
: mHookOwner(std::make_unique<HookOwner>()),
  mProxyRegistry(std::make_unique<ProxyRegistry>()) {
    mc::readCameraOverride = [](AndroidGameRuntime const& rt) -> std::optional<keyframe::CameraRenderState> {
        if (!rt.mCameraOverrideActive.load(std::memory_order_acquire)) return std::nullopt;
        std::lock_guard lock(rt.mOverrideMutex);
        auto const& ov = rt.mCameraOverride;
        if (!ov.active) return std::nullopt;
        return keyframe::CameraRenderState{ov.x, ov.y, ov.z, ov.yaw, ov.pitch, presentationHooks.roll.load(), ov.fov};
    };
}

AndroidGameRuntime::~AndroidGameRuntime() = default;

bool AndroidGameRuntime::initialize() {
    std::unique_lock lock(mLifecycleMutex);
    if (mInitialized) {
        return !mStopping.load() && mAnchors.mcpeFound && mUpdateHooked.load(std::memory_order_acquire);
    }

    mStopping.store(true, std::memory_order_release);
    {
        std::lock_guard throttleLock(mExportThrottleMutex);
        mExportThrottleClosing = false;
    }
    double mainWaitMs = 0.0;
    bool   prefetched = false;
    mAnchors          = takeOrResolveAndroidGameAnchors(&mainWaitMs, &prefetched);
    playback::log::info(
        game::activeContext(),
        "AndroidGameRuntime: anchors ready (resolve_ms={:.2f} main_wait_ms={:.2f} prefetched={})",
        mAnchors.resolveMs,
        mainWaitMs,
        prefetched ? "true" : "false"
    );
    mDetourAnchors = mAnchors;
    mInitialized   = true;

    if (!mAnchors.mcpeFound) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: libminecraftpe.so not loaded; runtime hooks disabled"
        );
        return false;
    }

    mMcNewFn.store(resolveMinecraftNewFn(), std::memory_order_release);
    mMcDeleteFn.store(resolveMinecraftDeleteFn(), std::memory_order_release);
    if (!mMcNewFn.load(std::memory_order_acquire) || !mMcDeleteFn.load(std::memory_order_acquire)) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: failed to resolve Minecraft operator new or delete"
        );
    }
    mCiSceneStackOff = resolveCiSceneStackOff(mDetourAnchors);

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (isCodePtrInImage(mDetourAnchors.ciUpdateVa, mDetourAnchors)) {
        if (mHookOwner->updateHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.ciUpdateVa)),
                hookEntry<&clientInstanceUpdateDetour>(),
                &mOrigUpdate,
                pl::memory::HookPriority::High
            )) {
            mUpdateHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook ClientInstance::update");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: ClientInstance::update anchor unresolved; update hook skipped"
        );
    }

    // Keep the existing export tick hook for the runtime lifetime. ClientInstance
    // still ticks when level simulation is paused or graphics are suppressed.
    (void)installDetour(
        mDetourAnchors.clientInstanceOnTickVa,
        mDetourAnchors,
        hookEntry<&clientInstanceOnTickDetour>(),
        mOrigClientInstanceOnTick,
        mHookOwner->clientInstanceOnTickHook,
        mClientInstanceOnTickHooked,
        "ClientInstance::onTick"
    );

    if (isCodePtrInImage(mDetourAnchors.levelTickVa, mDetourAnchors)) {
        if (mHookOwner->levelTickHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.levelTickVa)),
                hookEntry<&levelTickDetour>(),
                &mOrigLevelTick,
                pl::memory::HookPriority::Normal
            )) {
            mLevelTickHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook Level::tick");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: Level::tick anchor unresolved; tick hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.loopbackSendVa, mDetourAnchors)) {
        if (mHookOwner->packetHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.loopbackSendVa)),
                hookEntry<&loopbackSendDetour>(),
                &mOrigLoopbackSend,
                // Match ClientInstance::update so replay packet isolation runs before Normal-priority observers and
                // taps.
                pl::memory::HookPriority::High
            )) {
            mLoopbackSendHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook LoopbackPacketSender::send");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: LoopbackPacketSender::send anchor unresolved; packet hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.mscTickVa, mDetourAnchors) && mDetourAnchors.mscScreenModelOff >= 0) {
        if (mHookOwner->mscTickHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.mscTickVa)),
                hookEntry<&minecraftScreenControllerTickDetour>(),
                &mOrigMscTick,
                pl::memory::HookPriority::Normal
            )) {
            mMscTickHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: failed to hook MinecraftScreenController::tick"
            );
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: MinecraftScreenController::tick anchor unresolved; mscTick hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.smscTickVa, mDetourAnchors)
        && mc::stripTag(mDetourAnchors.smscTickVa) != mc::stripTag(mDetourAnchors.mscTickVa)
        && mDetourAnchors.mscScreenModelOff >= 0) {
        if (mHookOwner->smscTickHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.smscTickVa)),
                hookEntry<&startMenuScreenControllerTickDetour>(),
                &mOrigSmscTick,
                pl::memory::HookPriority::Normal
            )) {
            mSmscTickHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: failed to hook StartMenuScreenController::tick"
            );
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: StartMenuScreenController::tick anchor unresolved; smscTick hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.serverLevelSubTickVa, mDetourAnchors)) {
        if (mHookOwner->serverSubTickHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.serverLevelSubTickVa)),
                hookEntry<&serverLevelSubTickDetour>(),
                &mOrigServerLevelSubTick,
                pl::memory::HookPriority::Normal
            )) {
            mServerSubTickHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook ServerLevel::_subTick");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: ServerLevel::_subTick anchor unresolved; serverSubTick hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.mcPacketsCreatePacketVa, mDetourAnchors) && mDetourAnchors.packetHandlerOff >= 0
        && mDetourAnchors.dispatcherHandleSlot == 2) {
        if (mHookOwner->createPacketHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.mcPacketsCreatePacketVa)),
                hookEntry<&createPacketDetour>(),
                &mOrigCreatePacket,
                // Match the desktop createPacket hook so replay wrapping runs before other packet observers.
                pl::memory::HookPriority::Highest
            )) {
            mCreatePacketHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: failed to hook MinecraftPackets::createPacket"
            );
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: MinecraftPackets::createPacket anchor unresolved; createPacket hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.optionsGetHideHudVa, mDetourAnchors)) {
        if (mHookOwner->optionsGetHideHudHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.optionsGetHideHudVa)),
                hookEntry<&optionsGetHideHudDetour>(),
                &mOrigOptionsGetHideHud,
                pl::memory::HookPriority::Normal
            )) {
            mOptionsGetHideHudHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook OptionRegistry::getHideHud");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: OptionRegistry::getHideHud anchor unresolved; forceHideHud hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.scHandleEventVa, mDetourAnchors)) {
        if (mHookOwner->scHandleEventHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.scHandleEventVa)),
                hookEntry<&screenControllerHandleEventDetour>(),
                &mOrigScHandleEvent,
                pl::memory::HookPriority::Normal
            )) {
            mScHandleEventHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: failed to hook ScreenController::handleEvent"
            );
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: ScreenController::handleEvent anchor unresolved; native UI event hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.scBind4Va, mDetourAnchors)) {
        if (mHookOwner->scBind4Hook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.scBind4Va)),
                hookEntry<&screenControllerBind4Detour>(),
                &mOrigScBind4,
                pl::memory::HookPriority::Normal
            )) {
            mScBindHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook ScreenController::bind");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: ScreenController::bind anchor unresolved; native UI bind hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.hscTickVa, mDetourAnchors)) {
        if (mHookOwner->hscTickHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.hscTickVa)),
                hookEntry<&hudScreenControllerTickDetour>(),
                &mOrigHscTick,
                pl::memory::HookPriority::Normal
            )) {
            mHscTickHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook HudScreenController::tick");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: HudScreenController::tick anchor unresolved; native HUD tick hook skipped"
        );
    }

    bool const setBoolReady     = isCodePtrInImage(mDetourAnchors.uiPropertyBagSetBoolVa, mDetourAnchors);
    bool const setStrReady      = isCodePtrInImage(mDetourAnchors.uiPropertyBagSetStringVa, mDetourAnchors);
    bool const leaveScreenReady = isCodePtrInImage(mDetourAnchors.msmLeaveScreenVa, mDetourAnchors);
    bool const nativeUiReady    = mScHandleEventHooked.load(std::memory_order_acquire)
                            && mScBindHooked.load(std::memory_order_acquire) && setBoolReady && setStrReady;
    mNativeUiHooked.store(nativeUiReady, std::memory_order_release);
    playback::log::info(
        game::activeContext(),
        "AndroidGameRuntime: native UI hooks ev={} bind={} hsc_tick={} set_bool={} set_str={} leave_screen={} ready={}",
        mScHandleEventHooked.load(std::memory_order_acquire) ? "true" : "false",
        mScBindHooked.load(std::memory_order_acquire) ? "true" : "false",
        mHscTickHooked.load(std::memory_order_acquire) ? "true" : "false",
        setBoolReady ? "true" : "false",
        setStrReady ? "true" : "false",
        leaveScreenReady ? "true" : "false",
        nativeUiReady ? "true" : "false"
    );

    if (!isCodePtrInImage(mDetourAnchors.lpApplyTurnDeltaVa, mDetourAnchors)) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: LocalPlayer::applyTurnDelta anchor unresolved; using ActorRotationComponent fallback"
        );
    }

    auto const& viewAnchors = mDetourAnchors;
    auto&       hooks       = presentationHooks;
    hooks.closing           = false;
    if (viewAnchors.hasCameraRollAnchors() && isCodePtrInImage(viewAnchors.matrixStackGetTopVa, viewAnchors)
        && isCodePtrInImage(viewAnchors.cameraUpdateVa, viewAnchors))
        installDetour(
            viewAnchors.lrpSetupCameraVa,
            viewAnchors,
            hookEntry<&setupCameraDetour>(),
            hooks.setupOriginal,
            mHookOwner->setupCameraHook,
            hooks.setup,
            "LevelRendererPlayer::setupCamera"
        );
    if (viewAnchors.inGamePlayScreenShouldRenderItemInHandVa)
        installDetour(
            viewAnchors.inGamePlayScreenShouldRenderItemInHandVa,
            viewAnchors,
            hookEntry<&shouldRenderHandsDetour>(),
            hooks.handsOriginal,
            mHookOwner->handsHook,
            hooks.hands,
            "InGamePlayScreen::_shouldRenderItemInHand"
        );
    if (viewAnchors.particleEngineTickVa)
        hooks.particle = installDetour(
            viewAnchors.particleEngineTickVa,
            viewAnchors,
            hookEntry<&particleEngineTickDetour>(),
            mOrigParticleEngineTick,
            mHookOwner->particleEngineTickHook,
            mParticleEngineTickHooked,
            "ParticleSystemEngine::tick"
        );
    if (viewAnchors.hasParticleRenderHooks()) {
        auto install = [&]<size_t I>(uintptr_t va, std::string_view name) {
            return installDetour(
                va, viewAnchors, hookEntry<&particleRenderDetour<I>>(), hooks.particleRenderOriginal[I],
                mHookOwner->particleRenderHooks[I], hooks.particleRenderInstalled[I], name
            );
        };
        hooks.particleRenderHooked =
            install.operator()<0>(viewAnchors.particleEngineRenderVa, "ParticleEngine::render")
            && install.operator()<1>(viewAnchors.particleSystemEngineRenderVa, "ParticleSystemEngine::render")
            && (!viewAnchors.particleEngineRenderCustomParticlesVa
                || install.operator()<2>(viewAnchors.particleEngineRenderCustomParticlesVa, "ParticleEngine::renderCustomParticles"));
    }
    if (viewAnchors.hasFrameAlphaAnchors()) {
        hooks.frame = installDetour(
            viewAnchors.gameRendererRenderCurrentFrameVa,
            viewAnchors,
            hookEntry<&gameRendererRenderCurrentFrameDetour>(),
            mOrigGameRendererRenderCurrentFrame,
            mHookOwner->gameRendererRenderCurrentFrameHook,
            mGameRendererRenderCurrentFrameHooked,
            "GameRenderer::renderCurrentFrame"
        );
        if (viewAnchors.screenContextFrameAlphaOff >= 0 && viewAnchors.inGamePlayScreenRenderLevelVa)
            installDetour(
                viewAnchors.inGamePlayScreenRenderLevelVa,
                viewAnchors,
                hookEntry<&renderLevelAlphaDetour>(),
                hooks.renderLevelOriginal,
                mHookOwner->renderLevelAlphaHook,
                hooks.renderLevel,
                "InGamePlayScreen::_renderLevel"
            );
        if (viewAnchors.screenContextGetFrameAlphaVa)
            installDetour(
                viewAnchors.screenContextGetFrameAlphaVa,
                viewAnchors,
                hookEntry<&frameAlphaDetour>(),
                hooks.alphaOriginal,
                mHookOwner->frameAlphaHook,
                hooks.alpha,
                "ScreenContext::getFrameAlpha"
            );
    }
    if (installDetour(
            mDetourAnchors.lrcCameraPosUpdaterVa,
            mDetourAnchors,
            hookEntry<&lrcCameraPosUpdaterDetour>(),
            mOrigLrcCameraPosUpdater,
            mHookOwner->lrcCameraPosUpdaterHook,
            mLrcCameraPosUpdaterHooked,
            "LevelRendererCamera pos updater"
        )) {
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: hooked LevelRendererCamera pos updater (posOff={} targetPosOff={})",
            mDetourAnchors.lrcCameraPosOff,
            mDetourAnchors.lrcCameraTargetPosOff
        );
    }

    if (installDetour(
            mDetourAnchors.lrpGetFovVa,
            mDetourAnchors,
            hookEntry<&lrpGetFovDetour>(),
            mOrigLrpGetFov,
            mHookOwner->lrpGetFovHook,
            mLrpGetFovHooked,
            "LevelRendererPlayer::getFov"
        )) {
        playback::log::info(game::activeContext(), "AndroidGameRuntime: hooked LevelRendererPlayer::getFov");
    }

    if (installDetour(
            mDetourAnchors.dimensionGetTimeOfDayVa,
            mDetourAnchors,
            hookEntry<&dimensionGetTimeOfDayDetour>(),
            mOrigDimensionGetTimeOfDay,
            mHookOwner->dimensionGetTimeOfDayHook,
            mDimensionGetTimeOfDayHooked,
            "Dimension::getTimeOfDay"
        )) {
        playback::log::info(game::activeContext(), "AndroidGameRuntime: hooked Dimension::getTimeOfDay");
    }

    if (installDetour(
            mDetourAnchors.lrpTickRainVa,
            mDetourAnchors,
            hookEntry<&lrpTickRainDetour>(),
            mOrigLrpTickRain,
            mHookOwner->lrpTickRainHook,
            mLrpTickRainHooked,
            "LevelRendererPlayer::tickRain"
        )) {
        playback::log::info(game::activeContext(), "AndroidGameRuntime: hooked LevelRendererPlayer::tickRain");
    }

    if (installDetour(
            mDetourAnchors.theEndDimensionTickVa,
            mDetourAnchors,
            hookEntry<&theEndDimensionTickDetour>(),
            mOrigTheEndDimensionTick,
            mHookOwner->theEndDimensionTickHook,
            mTheEndDimensionTickHooked,
            "TheEndDimension::tick"
        )) {
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: hooked TheEndDimension::tick (dragonFightOff={})",
            mDetourAnchors.theEndDimensionDragonFightOff
        );
    }

    if (mDetourAnchors.ssfLoadFromMemoryVa && mDetourAnchors.ssfPlayAtVa) {
        installDetour(
            mDetourAnchors.ssfLoadFromMemoryVa,
            mDetourAnchors,
            hookEntry<&ssfLoadFromMemoryDetour>(),
            mOrigSsfLoadFromMemory,
            mHookOwner->ssfLoadFromMemoryHook,
            mSsfLoadFromMemoryHooked,
            "SoundSystemFMOD::loadFromMemory"
        );
        installDetour(
            mDetourAnchors.ssfPlayAtVa,
            mDetourAnchors,
            hookEntry<&ssfPlayAtDetour>(),
            mOrigSsfPlayAt,
            mHookOwner->ssfPlayAtHook,
            mSsfPlayAtHooked,
            "SoundSystemFMOD::playAt"
        );
    }
    mHasWorldLaunchHooks.store(mAnchors.hasWorldLaunchHooks(), std::memory_order_release);
    mHasPacketReplayHooks.store(mAnchors.hasPacketReplayHooks(), std::memory_order_release);
#else
    playback::log::warn(game::activeContext(), "AndroidGameRuntime: preloader hook backend unavailable in this build");
#endif

    bool const updateHookedResult = mUpdateHooked.load(std::memory_order_acquire);
    // Outstanding proxy packets acquire this flag without taking mLifecycleMutex.
    // Publish anchors and hook state together, before the preview and HUD helpers check it.
    mStopping.store(false, std::memory_order_release);
    lock.unlock();
    // Preview support is queried before the first enable request. Install dormant hooks now.
    if (updateHookedResult && hasScreenPreviewHooks()) {
        std::lock_guard keepOpenLock(mContainerKeepOpenMutex);
        installContainerKeepOpenLocked();
    }
    if (mHudVisibilityEnabled.load(std::memory_order_acquire)) {
        setHudVisibilityEnabled(true);
    }
    return updateHookedResult;
}

bool AndroidGameRuntime::shutdown() {
    presentationHooks.closing = true;
    // Finish pending detach work while the game-thread gate and native receivers are still live.
    if (!isStopping() && (presentationHooks.active || presentationHooks.restorePending) && !runOnGameThreadSync([] {
            game::restorePresentation(game::activeContext());
            return !presentationHooks.active && !presentationHooks.restorePending;
        }))
        return false;
    // Fence new disables before the final game-thread restore. Once stopping is set, queued
    // work is discarded and ClientInstance::update no longer services the sync gate.
    bool restoreThrottle;
    {
        std::lock_guard lock(mExportThrottleMutex);
        mExportThrottleClosing   = true;
        mExportThrottleRequested = false;
        restoreThrottle          = mSavedExportThrottling.saved;
    }
    if (restoreThrottle) {
        auto restore = [this] {
            applyExportThrottling(mClientInstance.load(std::memory_order_acquire));
            std::lock_guard lock(mExportThrottleMutex);
            return !mSavedExportThrottling.saved;
        };
        if (!runOnGameThreadSync(restore)) {
            // The client may already have stopped pumping updates. The sync gate has cancelled
            // or joined its callback, and the throttle lock serializes any last in-flight update.
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: restoring export throttling during teardown without a client update"
            );
            if (!restore())
                playback::log::warn(
                    game::activeContext(),
                    "AndroidGameRuntime: export throttling restore lost its live client"
                );
        }
    }
    {
        std::queue<GameTask> discarded;
        {
            // Keep the sync gate live for retries, and exclude replacement mounts until stopping is published.
            std::unique_lock packs(mResourcePackMutex, std::try_to_lock);
            if (!packs || !unmountReplayResourcePacksLocked()) {
                playback::log::warn(
                    game::activeContext(),
                    "AndroidGameRuntime: replay pack removal unconfirmed; retaining runtime for retry"
                );
                return false;
            }
            std::scoped_lock lock(mBgfxResizeMutex, mTaskMutex);
            if (presentationHooks.active || presentationHooks.restorePending) return false;
            if (hasPendingExportViewportRestore()) {
                playback::log::warn(
                    game::activeContext(),
                    "AndroidGameRuntime: viewport restore pending; retaining runtime for retry"
                );
                return false;
            }
            mStopping.store(true, std::memory_order_release);
            discarded.swap(mGameTasks);
        }
        while (!discarded.empty()) {
            discarded.front().discard();
            discarded.pop();
        }
    }
    mResourcePackRepoReady.store(false, std::memory_order_release);
    setExportSubjectHidden(false);
    mRecordingPacketsActive.store(false, std::memory_order_release);
    mReplayIsolationActive.store(false, std::memory_order_release);
    mReplayWorldJoined.store(false, std::memory_order_release);
    mSuppressServerSubTick.store(false, std::memory_order_release);
    mForceHideHud.store(false, std::memory_order_release);
    {
        // Fence installers that observed !mStopping, then release feature locks
        // before waiting for any in-flight detour that might need them.
        std::scoped_lock lock(
            mLifecycleMutex,
            mHudVisibilityMutex,
            mBgfxResizeMutex,
            mContainerKeepOpenMutex,
            mOfflineRenderTimeMutex,
            mSolidSkyMutex,
            mExportClockMutex,
            mRenderChunkMutex,
            mFmodNrtMutex,
            mEntityRenderMutex
        );
        mUpdateHooked.store(false, std::memory_order_release);
        mLevelTickHooked.store(false, std::memory_order_release);
        mClientInstanceOnTickHooked.store(false, std::memory_order_release);
        mLoopbackSendHooked.store(false, std::memory_order_release);
        mMscTickHooked.store(false, std::memory_order_release);
        mSmscTickHooked.store(false, std::memory_order_release);
        mServerSubTickHooked.store(false, std::memory_order_release);
        mCreatePacketHooked.store(false, std::memory_order_release);
        mOptionsGetHideHudHooked.store(false, std::memory_order_release);
        mScHandleEventHooked.store(false, std::memory_order_release);
        mScBindHooked.store(false, std::memory_order_release);
        mHscTickHooked.store(false, std::memory_order_release);
        mLrcCameraPosUpdaterHooked.store(false, std::memory_order_release);
        presentationHooks.setup = presentationHooks.hands = presentationHooks.particle = false;
        presentationHooks.particleRenderHooked = false;
        for (auto& installed : presentationHooks.particleRenderInstalled) installed = false;
        presentationHooks.frame = presentationHooks.renderLevel = presentationHooks.alpha = false;
        presentationHooks.reset();
        mGameRendererRenderCurrentFrameHooked = false;
        mParticleEngineTickHooked = false;
        mLrpGetFovHooked.store(false, std::memory_order_release);
        mDimensionGetTimeOfDayHooked.store(false, std::memory_order_release);
        mLrpTickRainHooked.store(false, std::memory_order_release);
        mTheEndDimensionTickHooked.store(false, std::memory_order_release);
        mSsfLoadFromMemoryHooked.store(false, std::memory_order_release);
        mSsfPlayAtHooked.store(false, std::memory_order_release);
        mNativeUiHooked.store(false, std::memory_order_release);
        mHasWorldLaunchHooks.store(false, std::memory_order_release);
        mHasPacketReplayHooks.store(false, std::memory_order_release);
        mNameTagHooked.store(false, std::memory_order_release);
        mBgfxGlContextResizeHooked.store(false, std::memory_order_release);
        mBgfxResizeHooked.store(false, std::memory_order_release);
    }
    if (!mHookOwner->tryUnhook()) {
        playback::log::error(
            game::activeContext(),
            "AndroidGameRuntime: trampoline drain or unhook failed; retaining hooks for retry"
        );
        return false;
    }
    if (!waitForActiveDetours()) {
        playback::log::error(
            game::activeContext(),
            "AndroidGameRuntime: detour drain timed out; retaining runtime state for shutdown retry"
        );
        return false;
    }

    clearDimensionRuntime(true);
    releaseCapturedItemRegistry();
    mInGameUpdate.store(false, std::memory_order_release);
    mLoggedItemRegistryCapture.store(false, std::memory_order_release);
    cancelAndroidGameAnchorsPrefetch();
    mLoggedFirstSubChunkReqBytes.store(false, std::memory_order_release);
    {
        std::lock_guard lock(mPendingSubChunkRequestsMutex);
        mPendingSubChunkRequests.clear();
    }
    clearCameraOverride();
    {
        std::lock_guard lock(mRayMutex);
        mPendingRay.reset();
        mCachedClipDistance.reset();
    }
    clearBlockPickState();
    releaseContainerKeepOpen();
    releaseOfflineRenderTimeHooks();
    (void)setSeekFreezeEnabled(false);
    setSeekFreezeInputProvider({});
    (void)setExportClockHooksEnabled(false);
    (void)setSolidSkyEnabled(false);
    (void)setRenderChunkHooksEnabled(false);
    (void)setFmodNrtHooksEnabled(false);
    (void)setEntityRenderHooksEnabled(false);
    setExportSubjectProvider({});
    setAppliedReplayTickProvider({});
    clearEntityVisibility();

    {
        std::lock_guard lock(mBgfxResizeMutex);
        mExportRenderWidth.store(0u, std::memory_order_release);
        mExportRenderHeight.store(0u, std::memory_order_release);
        mExportFboReleasePending.store(false, std::memory_order_release);
        mExportRestoreSuppressFrames.store(0, std::memory_order_release);
        mSuppressGlContextResize.store(false, std::memory_order_release);
        clearOrigPtr(mOrigBgfxGlSubmit);
        clearOrigPtr(mOrigBgfxGlContextResize);
    }
    setMemorySoundRecordCallback({});

    {
        std::lock_guard clock(mTickCallbackMutex);
        mTickCallback         = {};
        mClientUpdateCallback = {};
    }

    {
        std::lock_guard plock(mPacketRecordCallbackMutex);
        mPacketRecordCallback = {};
    }

    {
        std::lock_guard wlock(mWorldExitCallbackMutex);
        mWorldExitCallback = {};
    }

    {
        std::lock_guard elock(mWorldEntitiesProviderMutex);
        mWorldEntitiesProvider = {};
    }

    {
        std::lock_guard nlock(mNativeUiCallbacksMutex);
        mNativeUiCallbacks = {};
        mHasLastHudSig     = false;
        mLastHudSig        = 0;
    }

    clearCapturedNetworkState();

    {
        std::lock_guard lock(mLifecycleMutex);
        if (mStopping.load(std::memory_order_acquire)) {
            clearOrigPtr(mOrigUpdate);
            clearOrigPtr(mOrigLevelTick);
            clearOrigPtr(mOrigServerLevelSubTick);
            clearOrigPtr(mOrigLoopbackSend);
            clearOrigPtr(mOrigMscTick);
            clearOrigPtr(mOrigSmscTick);
            clearOrigPtr(mOrigCreatePacket);
            clearOrigPtr(mOrigOptionsGetHideHud);
            clearOrigPtr(mOrigScHandleEvent);
            clearOrigPtr(mOrigScBind4);
            clearOrigPtr(mOrigHscTick);
            clearOrigPtr(mOrigLrcCameraPosUpdater);
            clearOrigPtr(mOrigLrpGetFov);
            clearOrigPtr(mOrigDimensionGetTimeOfDay);
            clearOrigPtr(mOrigLrpTickRain);
            clearOrigPtr(mOrigTheEndDimensionTick);
            clearOrigPtr(mOrigSsfLoadFromMemory);
            clearOrigPtr(mOrigSsfPlayAt);
            clearOrigPtr(mOrigExtractRenderTextObjects);
            clearOrigPtr(mOrigSceneClearPassCreate);
            clearOrigPtr(mOrigLrcRenderSky);
            clearOrigPtr(mOrigLrcRenderClouds);
            clearOrigPtr(mOrigMcUpdateGraphics);
            clearOrigPtr(mOrigTimerAdvanceTime);
            clearOrigPtr(mOrigClientInstanceOnTick);
            clearOrigPtr(mOrigGameRendererRenderCurrentFrame);
            clearOrigPtr(mOrigRenderChunkEndRebuild);
            clearOrigPtr(mOrigSsfUpdate);
            clearOrigPtr(mOrigSsfUpdateThunk);
            clearOrigPtr(mOrigSsfStreamPause);
            clearOrigPtr(mOrigActorRenderDispatcherRender6);
            clearOrigPtr(mOrigActorRenderDispatcherRender5);
            clearOrigPtr(mOrigActorRenderDispatcherRender3);
            mGameRenderer.store(nullptr, std::memory_order_release);
            mSoundSystemFmod.store(nullptr, std::memory_order_release);
            mFmodSystem.store(nullptr, std::memory_order_release);
            mRenderChunkRebuildCount.store(0u, std::memory_order_release);
            mUpdateGraphicsDepth.store(0, std::memory_order_release);
            {
                std::lock_guard throttleLock(mExportThrottleMutex);
                mSavedExportThrottling = SavedExportThrottling{};
            }
            mMcNewFn.store(nullptr, std::memory_order_release);
            mMcDeleteFn.store(nullptr, std::memory_order_release);
            mInjectingPacket.store(nullptr, std::memory_order_release);
            mGameThreadId.store(std::thread::id{}, std::memory_order_release);
            mInGameUpdate.store(false, std::memory_order_release);
            mInClientInstanceUpdate.store(false, std::memory_order_release);
            mInWorld.store(false, std::memory_order_release);
            mInServer.store(false, std::memory_order_release);
            mIsLeaveGameDone.store(true, std::memory_order_release);
            mWorldsPathCaptured.store(false, std::memory_order_release);
            mClientInstance.store(nullptr, std::memory_order_release);
            game::activeContext().clientInstance.store(nullptr);
            mLocalDimensionId.store(-1, std::memory_order_release);
            mLocalGameType.store(0, std::memory_order_release);
            setLevelDefaultGameType(0);
            setReplayDefaultGameType(0);
            mLocalDimensionReadLatch.reset();
            mLoggedDimensionId.store(false, std::memory_order_release);
            mLoggedDimensionProbe.store(false, std::memory_order_release);
            mLoggedDimensionProbeBase = false;
            mDimensionProbeLogTick    = 0;
            mDimensionTransitionScreen.store(false, std::memory_order_release);
            mScreenModel.store(nullptr, std::memory_order_release);
            mPacketsSinceTick.store(0u, std::memory_order_release);
            mInjectReadFailCount.store(0u, std::memory_order_release);
            mCiSceneStackOff = -1;
            mAnchors         = AndroidGameAnchors{};
            mDetourAnchors   = AndroidGameAnchors{};
            mInitialized     = false;
        }
    }

    {
        std::lock_guard poseLock(mPoseMutex);
        mLivePose = AndroidLivePose{};
    }
    {
        std::lock_guard camLock(mCameraProjectionMutex);
        mRendererCameraState.reset();
        mProjectionQueue.reset();
    }
    mLastEffectiveFov.store(core::camera::kDefaultCameraFov, std::memory_order_release);
    {
        std::lock_guard slock(mScreenMutex);
        mTopScreen.clear();
    }
    {
        std::lock_guard wlock(mWorldsPathMutex);
        mWorldsBasePath.clear();
    }
    return true;
}

bool AndroidGameRuntime::isInitialized() const {
    std::lock_guard lock(mLifecycleMutex);
    return mInitialized;
}

bool AndroidGameRuntime::isStopping() const { return mStopping.load(std::memory_order_acquire); }

bool AndroidGameRuntime::isMcUpdateGraphicsHooked() const {
    return mMcUpdateGraphicsHooked.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::hasRetainedState() const noexcept {
    if (hasPendingExportViewportRestore() || mActiveDetours.load() || gDispatch.active.load()) return true;
    std::unique_lock packs(mResourcePackMutex, std::try_to_lock);
    if (!packs || mPackOwnership || !mActivePackMountDir.empty()) return true;
    std::lock_guard lock(gDispatch.mutex);
    return gDispatch.installed || gDispatch.leases || gDispatch.active.load() || mActiveDetours.load();
}

bool AndroidGameRuntime::waitForActiveDetours(int timeoutMs) const noexcept {
    auto idle = [this] { return !mActiveDetours.load() && !gDispatch.active.load(); };
    if (idle()) return true;
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (idle()) {
            return std::chrono::steady_clock::now() < deadline;
        }
    }
    return false;
}

void AndroidGameRuntime::setTickCallback(TickCallback cb) {
    std::lock_guard lock(mTickCallbackMutex);
    mTickCallback = std::move(cb);
}

void AndroidGameRuntime::setClientUpdateCallback(std::function<void()> cb) {
    std::lock_guard lock(mTickCallbackMutex);
    mClientUpdateCallback = std::move(cb);
}

bool AndroidGameRuntime::setMemorySoundRecordCallback(MemorySoundRecordCallback cb) {
    std::lock_guard lock(mMemorySoundRecordMutex);
    if (cb && (mStopping.load() || !mSsfLoadFromMemoryHooked.load() || !mSsfPlayAtHooked.load()
               || !loadOrigPtr(mOrigSsfLoadFromMemory) || !loadOrigPtr(mOrigSsfPlayAt))) return false;
    mPendingMemorySounds.clear();
    mMemorySoundRecordCallback.swap(cb);
    return true;
}

void AndroidGameRuntime::setWorldExitCallback(WorldExitCallback cb) {
    std::lock_guard lock(mWorldExitCallbackMutex);
    mWorldExitCallback = std::move(cb);
}

AndroidRuntimeStatus AndroidGameRuntime::status() const {
    AndroidRuntimeStatus out;
    {
        std::lock_guard lock(mLifecycleMutex);
        out.anchorsResolved = mAnchors.mcpeFound;
        out.majorLine       = mAnchors.majorLine;
        out.buildIdHex      = mAnchors.buildIdHex;
        out.anchorResolveMs = mAnchors.resolveMs;
    }
    out.updateHooked                = mUpdateHooked.load(std::memory_order_acquire);
    out.levelTickHooked             = mLevelTickHooked.load(std::memory_order_acquire);
    out.packetHooked                = mLoopbackSendHooked.load(std::memory_order_acquire);
    out.mscTickHooked               = mMscTickHooked.load(std::memory_order_acquire);
    out.serverSubTickHooked         = mServerSubTickHooked.load(std::memory_order_acquire);
    out.createPacketHooked          = mCreatePacketHooked.load(std::memory_order_acquire);
    out.optionsGetHideHudHooked     = mOptionsGetHideHudHooked.load(std::memory_order_acquire);
    out.scHandleEventHooked         = mScHandleEventHooked.load(std::memory_order_acquire);
    out.scBindHooked                = mScBindHooked.load(std::memory_order_acquire);
    out.hscTickHooked               = mHscTickHooked.load(std::memory_order_acquire);
    out.dimensionGetTimeOfDayHooked = mDimensionGetTimeOfDayHooked.load(std::memory_order_acquire);
    out.lrpTickRainHooked           = mLrpTickRainHooked.load(std::memory_order_acquire);
    out.theEndDimensionTickHooked   = mTheEndDimensionTickHooked.load(std::memory_order_acquire);
    out.solidSkyHooked              = mSolidSkyHooked.load(std::memory_order_acquire);
    out.exportClockHooked           = mExportClockHooked.load(std::memory_order_acquire);
    out.bgfxExportResizeHooked      = mBgfxResizeHooked.load(std::memory_order_acquire);
    out.renderChunkHooked           = mRenderChunkHooked.load(std::memory_order_acquire);
    out.fmodNrtHooked               = isFmodNrtHooksInstalled();
    out.entityRenderHooked          = isEntityRenderHooksInstalled();
    out.resourcePackRepoReady       = areResourcePacksReady();
    out.nativeUiHooked              = mNativeUiHooked.load(std::memory_order_acquire);
    out.hasClient                   = isSanePtr(mClientInstance.load(std::memory_order_acquire));
    out.hasScreenModel              = isSanePtr(mScreenModel.load(std::memory_order_acquire));
    out.worldLaunchReady            = canLaunchReplayWorld();
    out.inWorld                     = mInWorld.load(std::memory_order_acquire);
    out.topScreen                   = currentTopScreen();
    out.updateTicks                 = mUpdateTicks.load(std::memory_order_relaxed);
    out.levelTicks                  = mLevelTicks.load(std::memory_order_relaxed);
    out.observedPackets             = mObservedPackets.load(std::memory_order_relaxed);
    return out;
}

AndroidGameAnchors const& AndroidGameRuntime::anchors() const noexcept { return mAnchors; }

bool AndroidGameRuntime::isInWorld() const noexcept { return mInWorld.load(std::memory_order_acquire); }

// Session, identity and screen state

bool AndroidGameRuntime::isInServer() const noexcept { return mInServer.load(std::memory_order_acquire); }

uint64_t AndroidGameRuntime::worldSessionId() const noexcept { return mWorldSessionId.load(std::memory_order_acquire); }

uint64_t AndroidGameRuntime::ensureConnectionId() noexcept {
    auto id = connectionId();
    while (!id) {
        auto const next = mConnectionCounter.fetch_add(1, std::memory_order_relaxed) + 1;
        if (next && mConnectionId.compare_exchange_strong(id, next, std::memory_order_acq_rel)) return next;
    }
    return id;
}

auto AndroidGameRuntime::activeWorldIdentity() const
    -> decltype(std::declval<AndroidGameRuntime const&>().activeWorldIdentity()) {
    std::lock_guard lock(mDimensionMutex);
    return {worldSessionId(), mObservedLevelId, mObservedWorldName, mInServer.load(std::memory_order_acquire)};
}

auto AndroidGameRuntime::readLocalIdentity() const
    -> decltype(std::declval<AndroidGameRuntime const&>().readLocalIdentity()) {
    std::lock_guard               lock(mDimensionMutex);
    decltype(readLocalIdentity()) snapshot{};
    snapshot.worldSessionId = worldSessionId();
    if (!snapshot.worldSessionId || snapshot.worldSessionId != mLocalIdentityWorldSessionId) return snapshot;
    snapshot.playerAvailable = mLocalPlayerAvailable;
    if (snapshot.playerAvailable) snapshot.gameType = mLocalGameType.load(std::memory_order_acquire);
    snapshot.uniqueId        = mLocalPlayerUniqueId;
    if (mLocalPlayerRuntimeId != 0) snapshot.runtimeId = mLocalPlayerRuntimeId;
    if (mLocalPlayerUuid[0] != 0 || mLocalPlayerUuid[1] != 0) {
        auto& uuid = snapshot.uuid.emplace();
        std::memcpy(uuid.data(), mLocalPlayerUuid.data(), uuid.size());
    }
    return snapshot;
}

bool AndroidGameRuntime::isClientTickReady() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mLevelTickHooked.load(std::memory_order_acquire)
        && mUpdateHooked.load(std::memory_order_acquire);
}

std::string AndroidGameRuntime::currentTopScreen() const {
    std::lock_guard lock(mScreenMutex);
    return mTopScreen;
}

bool AndroidGameRuntime::isOnGameThread() const noexcept {
    return std::this_thread::get_id() == mGameThreadId.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::hasScreenPreviewHooks() const noexcept {
    return !mStopping.load() && mUpdateHooked.load() && mCiSceneStackOff >= 0 && mDetourAnchors.hasScreenPreviewHooks();
}

bool AndroidGameRuntime::popTopScreenIfExpected(std::string_view expected) {
    if (expected.empty() || !hasScreenPreviewHooks()) return false;
    if (!isOnGameThread()) {
        enqueueGameThreadCallback([this, name = std::string(expected)] { (void)popTopScreenIfExpected(name); });
        return true;
    }
    void* const stack = pollTopScreenName(mClientInstance.load());
    if (!stack) return false;
    auto const name = currentTopScreen();
    if (name != expected) return false;

    auto const& a       = mDetourAnchors;
    auto const  resolve = [&](int slot, uintptr_t fallback) {
        if (slot >= 0 && slot < a.sceneStackSlotCount) {
            auto const* vt = reinterpret_cast<void const*>(mc::stripTag(a.vtableSceneStack));
            auto const  fn = readField<uintptr_t>(vt, slot * 8);
            if (isCodePtrInImage(fn, a)) return mc::stripTag(fn);
        }
        return isCodePtrInImage(fallback, a) ? mc::stripTag(fallback) : uintptr_t{};
    };
    auto const count = resolve(a.sceneStackGetScheduledPopCountSlot, a.sceneStackGetScheduledPopCountVa);
    auto const pop   = resolve(a.sceneStackSchedulePopSlot, a.sceneStackSchedulePopVa);
    if (!count || !pop || reinterpret_cast<uint32_t (*)(void*)>(count)(stack) != 0) return false;

    // schedulePop borrows the vector; long strings point into the live, nul-terminated name.
    McLibcxxString entry;
    if (name.size() <= 22) {
        entry.words[0] = name.size() << 1;
        std::memcpy(reinterpret_cast<char*>(entry.words) + 1, name.data(), name.size());
    } else {
        entry.words[0] = (name.capacity() + 1u) | 1u;
        entry.words[1] = name.size();
        entry.words[2] = reinterpret_cast<uintptr_t>(name.data());
    }
    RawOpaqueVector screens;
    screens.begin = &entry;
    screens.end = screens.cap = &entry + 1;
    reinterpret_cast<void (*)(void*, RawOpaqueVector const&)>(pop)(stack, screens);
    return true;
}

std::string AndroidGameRuntime::currentMajorLine() const {
    std::lock_guard lock(mLifecycleMutex);
    return mAnchors.majorLine;
}

// Game-thread queue and synchronization

void AndroidGameRuntime::enqueueGameThreadCallback(std::function<void()> fn) {
    if (!fn) {
        return;
    }
    enqueueGameTask([cb = std::move(fn)](void*) mutable {
        if (cb) {
            cb();
        }
    });
}

bool AndroidGameRuntime::flushGameThreadTasks(uint32_t timeoutMs) {
    void*             ci;
    bool              inlineDrain;
    std::future<bool> result;
    {
        std::unique_lock lock(mTaskMutex);
        auto const       gameThread = mGameThreadId.load(std::memory_order_acquire);
        inlineDrain                 = gameThread == std::this_thread::get_id();
        ci                          = mClientInstance.load(std::memory_order_acquire);
        if (mGameTasks.empty() && (inlineDrain || !mRunningGameTasks)) return !hasPendingExportViewportRestore();
        // Both markers persist until shutdown. Before the first update there is no game state to restore.
        if (!ci && gameThread == std::thread::id{} && !mRunningGameTasks && !hasPendingExportViewportRestore()) {
            std::queue<GameTask> discarded;
            discarded.swap(mGameTasks);
            lock.unlock();
            while (!discarded.empty()) {
                discarded.front().discard();
                discarded.pop();
            }
            return !hasPendingExportViewportRestore();
        }
        if (mStopping.load() || !mUpdateHooked.load() || !isSanePtr(ci) || gameThread == std::thread::id{}) {
            return false;
        }
        if (!inlineDrain) {
            // A fence must never evict the very work it is waiting for.
            if (mGameTasks.size() >= kMaxCleanupGameTasks) return false;
            auto fence = std::make_shared<std::promise<bool>>();
            result     = fence->get_future();
            mGameTasks.push({[fence](void* client) { fence->set_value(client != nullptr); }, true, ++mLastTaskSerial});
        }
        mProtectedThrough = mLastTaskSerial;
    }
    if (inlineDrain) {
        drainGameTasks(ci);
        return !hasPendingExportViewportRestore();
    }
    return result.wait_for(std::chrono::milliseconds(timeoutMs)) == std::future_status::ready && result.get()
        && !hasPendingExportViewportRestore();
}

void AndroidGameRuntime::enqueueGameTask(std::function<void(void* ci)> fn, bool notifyOnDiscard, bool protect) {
    if (!fn) return;
    GameTask task{std::move(fn), notifyOnDiscard};
    GameTask discarded;
    {
        std::lock_guard lock(mTaskMutex);
        bool const      full = mGameTasks.size() >= kMaxQueuedGameTasks;
        if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)
            || mGameTasks.size() >= kMaxCleanupGameTasks
            || (full && !protect && mGameTasks.front().serial <= mProtectedThrough)) {
            discarded = std::move(task);
        } else {
            task.serial = ++mLastTaskSerial;
            mGameTasks.push(std::move(task));
            if (protect) mProtectedThrough = mLastTaskSerial;
            if (full && mGameTasks.front().serial > mProtectedThrough) {
                discarded = std::move(mGameTasks.front());
                mGameTasks.pop();
            }
        }
    }
    discarded.discard();
}

void AndroidGameRuntime::drainGameTasks(void* ci) {
    // Coalesce cross-thread requests outside the bounded task queue so a restore cannot be evicted.
    applyExportThrottling(ci);
    uint64_t through;
    {
        std::lock_guard lock(mTaskMutex);
        through = mLastTaskSerial;
    }
    // Leave the tail visible to a reentrant inline flush, but defer new work to the next update.
    for (;;) {
        {
            GameTask task;
            {
                std::lock_guard lock(mTaskMutex);
                if (mGameTasks.empty() || mGameTasks.front().serial > through) return;
                task = std::move(mGameTasks.front());
                mGameTasks.pop();
                ++mRunningGameTasks;
            }
            if (mStopping.load(std::memory_order_acquire)) {
                task.discard();
            } else {
                try {
                    task.run(ci);
                } catch (...) {
                    playback::log::warn(game::activeContext(), "AndroidGameRuntime: game-thread task threw");
                }
            }
        }
        std::lock_guard lock(mTaskMutex);
        --mRunningGameTasks;
    }
}

bool AndroidGameRuntime::runOnGameThreadSync(std::function<bool()> fn) {
    if (!fn) {
        return false;
    }
    if (std::this_thread::get_id() == mGameThreadId.load(std::memory_order_acquire)) {
        return fn();
    }
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)) {
        return false;
    }

    struct SyncGate {
        std::mutex              mutex;
        std::condition_variable cv;
        std::atomic<bool>       claimed{false};
        bool                    done{false};
        bool                    ok{false};
    };

    auto gate = std::make_shared<SyncGate>();
    enqueueGameTask(
        [fn = std::move(fn), gate](void* ci) mutable {
            if (gate->claimed.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            bool ok = false;
            try {
                ok = ci && fn();
            } catch (...) {
                // Always notify once claimed, even when a native operation fails.
            }
            {
                std::lock_guard lk(gate->mutex);
                gate->ok   = ok;
                gate->done = true;
            }
            gate->cv.notify_all();
        },
        /*notifyOnDiscard=*/true
    );

    std::unique_lock lk(gate->mutex);
    if (!gate->cv.wait_for(lk, std::chrono::seconds(2), [&] {
            return gate->done || mStopping.load(std::memory_order_acquire);
        })) {
        if (!gate->claimed.exchange(true, std::memory_order_acq_rel)) {
            return false;
        }
        gate->cv.wait(lk, [&] { return gate->done; });
    } else if (!gate->done && !gate->claimed.exchange(true, std::memory_order_acq_rel)) {
        return false;
    } else if (!gate->done) {
        gate->cv.wait(lk, [&] { return gate->done; });
    }
    return gate->done && gate->ok;
}

// GUI scale and screen polling

float AndroidGameRuntime::gameGuiScale() const noexcept { return mGameGuiScale.load(std::memory_order_relaxed); }

void AndroidGameRuntime::refreshGameGuiScale(void* ci) noexcept {
    auto const& a = mDetourAnchors;
    if (!isSanePtr(ci) || a.ciGuiDataOff < 0 || a.guiDataScaleOff < 0) return;

    uintptr_t       guiData = 0;
    uintptr_t const field   = mc::stripTag(reinterpret_cast<uintptr_t>(ci)) + static_cast<uintptr_t>(a.ciGuiDataOff);
    if (!readProcessMemory(field, sizeof(guiData), &guiData) || !isSaneAddr(guiData)) return;

    float scales[2]{};
    if (!readProcessMemory(mc::stripTag(guiData) + static_cast<uintptr_t>(a.guiDataScaleOff), sizeof(scales), scales))
        return;
    auto const [scale, invScale] = scales;
    if (!std::isfinite(scale) || !std::isfinite(invScale) || scale < 0.5f || scale > 12.0f
        || std::abs(scale * invScale - 1.0f) >= 0.05f) {
        return;
    }
    float const previous = mGameGuiScale.exchange(scale, std::memory_order_relaxed);
    if (std::abs(scale - previous) > 0.01f) {
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: GUI scale changed from {} to {}",
            previous,
            scale
        );
    }
}

void* AndroidGameRuntime::pollTopScreenName(void* ci) {
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isSanePtr(ci) || mCiSceneStackOff < 0 || !isCodePtrInImage(a.sceneStackGetTopScreenNameVa, a)
        || !isSaneAddr(a.vtableSceneStack)) {
        return nullptr;
    }

    void* ss = readField<void*>(ci, mCiSceneStackOff);
    if (!isSanePtr(ss)) {
        return nullptr;
    }
    uintptr_t const ssVt = readField<uintptr_t>(ss, 0);
    if (mc::stripTag(ssVt) != mc::stripTag(a.vtableSceneStack)) {
        return nullptr;
    }

    McLibcxxString raw =
        reinterpret_cast<SceneStackGetTopScreenNameFn>(mc::stripTag(a.sceneStackGetTopScreenNameVa))(ss);
    std::string name = decodeAndFreeMcString(raw, mMcDeleteFn.load(std::memory_order_acquire));

    std::lock_guard lock(mScreenMutex);
    mTopScreen = std::move(name);
    return ss;
}

// Client and server ticks

bool AndroidGameRuntime::onClientInstanceUpdate(void* ci, bool a, bool b) {
    DetourDepthGuard depthGuard(mActiveDetours);
    struct ClientInstanceUpdateScope {
        std::atomic<bool>& flag;
        bool               prev;
        explicit ClientInstanceUpdateScope(std::atomic<bool>& f)
        : flag(f),
          prev(f.exchange(true, std::memory_order_acq_rel)) {}
        ~ClientInstanceUpdateScope() { flag.store(prev, std::memory_order_release); }
    } const gameUpdateScope(mInGameUpdate);

    if (!isSanePtr(ci) || ci != mClientInstance.load(std::memory_order_acquire)) {
        mResourcePackRepoReady.store(false, std::memory_order_release);
    }
    if (isSanePtr(ci)) {
        mClientInstance.store(ci, std::memory_order_release);
        game::activeContext().clientInstance.store(ci);
    }
    mGameThreadId.store(std::this_thread::get_id(), std::memory_order_release);

    AndroidGameAnchors const& anchors = mDetourAnchors;
    if (!mStopping.load(std::memory_order_acquire) && isSanePtr(ci)) {
        captureItemRegistryOnGameThread();
        std::function<void()> update;
        {
            std::lock_guard lock(mTickCallbackMutex);
            update = mClientUpdateCallback;
        }
        if (update) update();
        if (mExportRenderRestorePending.load(std::memory_order_acquire) && hasPendingExportViewportRestore()) {
            applyExportViewport(ci, 0, 0);
        } else {
            reapplyExportViewportOnGameThread(ci);
        }
    }

    if (isExportClockHooksInstalled()) {
        grantPendingOfflineReplayTick();
    }
    auto orig = reinterpret_cast<CiUpdateFn>(loadOrigPtr(mOrigUpdate));
    bool ret  = orig ? orig(ci, a, b) : false;
    if (isExportClockHooksInstalled()) {
        endOfflineReplayTickGrant();
    }

    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(ci)) {
        return ret;
    }

    ClientInstanceUpdateScope const ciUpdateScope(mInClientInstanceUpdate);

    uint64_t const tick = mUpdateTicks.fetch_add(1u, std::memory_order_relaxed) + 1u;
    // Capability queries also run on EGL and packet threads. Only the game thread may probe the repository.
    mResourcePackRepoReady.store(getResourcePackRepositoryOnGameThread() != nullptr, std::memory_order_release);
    refreshGameGuiScale(ci);
    drainGameTasks(ci);

    bool const prevInWorld  = mInWorld.load(std::memory_order_relaxed);
    bool const prevInServer = mInServer.load(std::memory_order_relaxed);

    // Use localPlayer presence rather than ciIsInGameVa (isInWorldAndNotShowingAnyMenuScreens),
    // which returns false whenever a menu screen such as pause_screen is open and would falsely trigger world exit.
    void* localPlayer = nullptr;
    if (isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        localPlayer = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(anchors.ciGetLocalPlayerVa))(ci);
    }
    bool inGame = isSanePtr(localPlayer);
    if (!isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors) && isCodePtrInImage(anchors.ciIsInGameVa, anchors)) {
        inGame = reinterpret_cast<CiBoolFn>(mc::stripTag(anchors.ciIsInGameVa))(ci);
    }
    mInWorld.store(inGame, std::memory_order_release);
    if (prevInWorld && !inGame) {
        game::restorePresentation(game::activeContext());
        // The next world has not published an id yet, so dimension reads are unsupported again.
        mLocalDimensionReadLatch.reset();
        mLoggedDimensionId.store(false, std::memory_order_release);
        mLoggedDimensionProbe.store(false, std::memory_order_release);
        mLoggedDimensionProbeBase = false;
        mDimensionProbeLogTick    = 0;
    }

    void*      mg       = getMinecraftGamePtr(ci, anchors);
    bool const inServer = isRemoteServerActive(mg, anchors);
    mInServer.store(inServer, std::memory_order_release);

    bool const prevLeaveDone = mIsLeaveGameDone.load(std::memory_order_relaxed);
    bool       leaveDoneNow  = prevLeaveDone;
    if (isCodePtrInImage(anchors.ciIsLeaveGameDoneVa, anchors)) {
        leaveDoneNow = reinterpret_cast<CiBoolFn>(mc::stripTag(anchors.ciIsLeaveGameDoneVa))(ci);
        mIsLeaveGameDone.store(leaveDoneNow, std::memory_order_release);
    }

    bool const wasActive           = prevInWorld || prevInServer;
    bool const active              = inGame || inServer;
    bool const exitedWorldOrServer = wasActive && !active;
    // Leave completion can lag the client exit that already cleared this session.
    bool const leaveFinishedEdge = !prevLeaveDone && leaveDoneNow && !active && worldSessionId() != 0;
    void*      clientLevel       = nullptr;
    if (inGame && isCodePtrInImage(anchors.ciGetLevelVa, anchors) && anchors.ciGetLevelSlot >= 0) {
        uintptr_t       getLevel = anchors.ciGetLevelVa;
        uintptr_t const ciVt     = readField<uintptr_t>(ci, 0);
        if (isSaneAddr(ciVt) && mc::stripTag(ciVt) == mc::stripTag(anchors.vtableClientInstance)) {
            uintptr_t const slotFn =
                readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(ciVt)), anchors.ciGetLevelSlot * 8);
            if (isCodePtrInImage(slotFn, anchors)) getLevel = slotFn;
        }
        clientLevel = reinterpret_cast<CiPtrFn>(mc::stripTag(getLevel))(ci);
    }
    {
        std::lock_guard lock(mTickDedupMutex);
        if (mStopping.load(std::memory_order_acquire)) return ret;
        if (active && (!wasActive || worldSessionId() == 0)) {
            setLevelDefaultGameType(0);
            (void)ensureConnectionId();
            auto const session = mWorldSessionCounter.fetch_add(1, std::memory_order_relaxed) + 1;
            mWorldSessionId.store(session, std::memory_order_release);
        }
        mClientLevel.store(isSanePtr(clientLevel) ? clientLevel : nullptr, std::memory_order_release);
        game::publishLevel(mClientLevel.load(), mClientNetworkHandler.load(), worldSessionId());
    }
    bool const endSession = exitedWorldOrServer || leaveFinishedEdge;
    if ((prevInWorld && !inGame) || endSession) clearDimensionRuntime(endSession);
    if (presentationHooks.restorePending) game::restorePresentation(game::activeContext());
    if (endSession) {
        mConnectionId.store(0, std::memory_order_release);
        {
            std::lock_guard lock(mMemorySoundRecordMutex);
            mPendingMemorySounds.clear();
        }
        if (exitedWorldOrServer) clearCapturedNetworkState();
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: detected world exit (prevInWorld={} prevInServer={})",
            prevInWorld ? 1 : 0,
            prevInServer ? 1 : 0
        );
        WorldExitCallback exitCb;
        {
            std::lock_guard lock(mWorldExitCallbackMutex);
            exitCb = mWorldExitCallback;
        }
        if (exitCb) {
            exitCb();
        }
    }

    if (!mWorldsPathCaptured.load(std::memory_order_acquire) && (tick % 15u) == 1u && isSanePtr(mg)) {
        captureWorldsBasePath(mg, anchors);
    }

    // Live pose must reflect the native observer. Camera overrides are scoped to rendering.
    if (!mCameraOverrideActive.load(std::memory_order_acquire)) resetTurnTrackingState();

    void* lp = nullptr;
    if (inGame && isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        lp = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(anchors.ciGetLocalPlayerVa))(ci);
    }

    // Sample on the game thread; sessionState may be queried from other threads.
    if (isSanePtr(clientLevel) && anchors.levelGetDefaultGameTypeSlot >= 0) {
        if (auto const fn = resolveInstanceVtableFn(clientLevel, anchors.levelGetDefaultGameTypeSlot, 0, anchors)) {
            int const rawLevelDefaultGameType = reinterpret_cast<int (*)(void*)>(fn)(clientLevel);
            if (core::protocol::isExplicitPlayerGameType(rawLevelDefaultGameType)) {
                setLevelDefaultGameType(rawLevelDefaultGameType);
            }
        }
    }
    int const rawPlayerGameType = isSanePtr(lp) && isCodePtrInImage(anchors.playerGetGameTypeVa, anchors)
        ? reinterpret_cast<int (*)(void*)>(mc::stripTag(anchors.playerGetGameTypeVa))(lp) : -1;
    auto const gameType = core::protocol::resolvePlayerGameType(rawPlayerGameType, levelDefaultGameType());
    mLocalGameType.store(gameType, std::memory_order_release);
    if (inGame && isSanePtr(lp)) {
        void* svc = (anchors.actorStateVectorOff >= 0) ? readField<void*>(lp, anchors.actorStateVectorOff) : nullptr;
        void* rotComp = (anchors.actorRotationOff >= 0) ? readField<void*>(lp, anchors.actorRotationOff) : nullptr;

        float liveFov        = 70.0f;
        bool  overrideActive = mCameraOverrideActive.load(std::memory_order_acquire);
        if (overrideActive) {
            std::lock_guard lock(mOverrideMutex);
            overrideActive = mCameraOverride.active;
            if (overrideActive) {
                liveFov = mCameraOverride.fov;
            }
        }

        AndroidLivePose pose{};
        if (isSanePtr(svc)) {
            Vec3Data const pos = readField<Vec3Data>(svc, 0);
            pose.hasPosition   = std::isfinite(pos.x) && std::isfinite(pos.y) && std::isfinite(pos.z);
            if (pose.hasPosition) {
                pose.x = pos.x;
                pose.y = pos.y;
                pose.z = pos.z;
            }
        }
        if (isSanePtr(rotComp)) {
            ActorRotationData const rot = readField<ActorRotationData>(rotComp, 0);
            pose.hasRotation            = std::isfinite(rot.pitch) && std::isfinite(rot.yaw);
            if (pose.hasRotation) {
                pose.pitch = rot.pitch;
                pose.yaw   = rot.yaw;
            }
        }
        pose.hasFov      = overrideActive && std::isfinite(liveFov) && liveFov > 1.0f && liveFov < 179.0f;
        pose.hasGrounded = false;
        pose.valid       = pose.hasPosition && pose.hasRotation;
        if (pose.hasFov) pose.fov = liveFov;

        std::lock_guard poseLock(mPoseMutex);
        mLivePose = pose;
    } else {
        std::lock_guard poseLock(mPoseMutex);
        mLivePose = AndroidLivePose{};
    }

    // Menu transitions must reach overlay input routing on the next in-world update.
    if (inGame || mReplayIsolationActive.load(std::memory_order_acquire) || (tick % 15u) == 1u) {
        pollTopScreenName(ci);
    }
    updateLocalDimensionSnapshot(ci);
    processPendingCameraRay();
    processPendingBlockPick();

    return ret;
}

void AndroidGameRuntime::onLevelTick(void* level) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<LevelTickFn>(loadOrigPtr(mOrigLevelTick));
    if (orig) {
        orig(level);
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return;
    }

    {
        std::lock_guard lock(mTickDedupMutex);
        if (!mClientTickDeduplicator.shouldAccept(
                level,
                mClientLevel.load(std::memory_order_acquire),
                mServerLevelAtomic.load(std::memory_order_acquire),
                isOnGameThread()
            )) {
            return;
        }
    }
    // Joined replay uses the client clock exclusively, including during seeks.
    if (mReplayWorldJoined.load(std::memory_order_acquire) && hasIndependentClientTick()) return;
    // The offline gate owns all ticks, including any nested or worker Level::tick.
    {
        std::lock_guard lock(mOfflineTickGateMutex);
        if (mOfflineTickGate.isActive()) return;
    }
    if (!isOnGameThread() || !mInGameUpdate.load(std::memory_order_acquire)) {
        enqueueGameThreadCallback([this, id = worldSessionId()] {
            if (id != worldSessionId()) return;
            if (mReplayWorldJoined.load(std::memory_order_acquire) && hasIndependentClientTick()) return;
            emitClientTick(false);
        });
        return;
    }
    emitClientTick(false);
}

bool AndroidGameRuntime::emitClientTick(bool authorized) {
    if (mStopping.load(std::memory_order_acquire) || !isOnGameThread()) return false;
    // Recheck deferred level ticks at delivery. Never hold the gate across ingress.
    {
        std::lock_guard lock(mOfflineTickGateMutex);
        if (mOfflineTickGate.isActive() != authorized) return false;
    }
    TickCallback cb;
    {
        std::lock_guard lock(mTickCallbackMutex);
        cb = mTickCallback;
    }
    if (!cb) return false;
    mLevelTicks.fetch_add(1u, std::memory_order_relaxed);
    return cb(1, mPacketsSinceTick.exchange(0u, std::memory_order_acq_rel));
}

void AndroidGameRuntime::onServerLevelSubTick(void* serverLevel) {
    DetourDepthGuard depthGuard(mActiveDetours);

    std::optional<PendingDimensionTeleport> pending;
    {
        std::lock_guard lock(mDimensionMutex);
        if (!mStopping.load()) {
            mServerLevel = serverLevel;
            mServerLevelAtomic.store(serverLevel, std::memory_order_release);
            pending.swap(mPendingDimensionTeleport);
        }
    }
    if (pending) {
        using Status          = game::Teleport::Outcome;
        auto const& request   = pending->request;
        bool const  sameLevel = pending->serverLevel == serverLevel;
        bool const  success   = sameLevel && executeDimensionTeleport(serverLevel, *pending);
        auto        status    = success ? Status::Succeeded : Status::Failed;
        if (!sameLevel || mStopping.load() || request.cancellation.isCancelled()) status = Status::Cancelled;
        if (pending->completion) pending->completion({request.generation, status});
    }

    if (!mStopping.load(std::memory_order_acquire) && mReplayIsolationActive.load(std::memory_order_acquire)
        && mSuppressServerSubTick.load(std::memory_order_acquire)) {
        return;
    }

    auto orig = reinterpret_cast<ServerLevelSubTickFn>(loadOrigPtr(mOrigServerLevelSubTick));
    if (orig) {
        orig(serverLevel);
    }
}

// Native screen controllers and bindings

void AndroidGameRuntime::captureScreenModelFromController(void* ctrl, char const* source) noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(ctrl)) {
        return;
    }
    int32_t const off = mDetourAnchors.mscScreenModelOff;
    if (off < 0) {
        return;
    }
    void* msm = readField<void*>(ctrl, off);
    if (!isSanePtr(msm)) {
        return;
    }
    void* prev = mScreenModel.exchange(msm, std::memory_order_release);
    if (prev == nullptr) {
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: captured ScreenModel via {}",
            source ? source : "unknown"
        );
    }
}

uint32_t AndroidGameRuntime::onMinecraftScreenControllerTick(void* controller) {
    DetourDepthGuard depthGuard(mActiveDetours);

    captureScreenModelFromController(controller, "mscTick");

    auto orig = reinterpret_cast<MscTickFn>(loadOrigPtr(mOrigMscTick));
    return orig ? orig(controller) : 0u;
}

uint32_t AndroidGameRuntime::onStartMenuScreenControllerTick(void* controller) {
    DetourDepthGuard depthGuard(mActiveDetours);

    captureScreenModelFromController(controller, "smscTick");

    auto orig = reinterpret_cast<MscTickFn>(loadOrigPtr(mOrigSmscTick));
    return orig ? orig(controller) : 0u;
}

void AndroidGameRuntime::leavePauseScreen(void* ctrl) noexcept {
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.msmLeaveScreenVa, a) || a.mscScreenModelOff < 0 || !isSanePtr(ctrl)) {
        return;
    }
    void* model = readField<void*>(ctrl, a.mscScreenModelOff);
    if (!isSanePtr(model)) {
        return;
    }
    static std::string const kEmptyString;
    reinterpret_cast<MsmLeaveScreenFn>(mc::stripTag(a.msmLeaveScreenVa))(model, &kEmptyString, false);
}

uint32_t AndroidGameRuntime::onScreenControllerHandleEvent(void* ctrl, void* screenEvent) {
    DetourDepthGuard depthGuard(mActiveDetours);
    auto             orig = reinterpret_cast<ScHandleEventFn>(loadOrigPtr(mOrigScHandleEvent));

    if (!mStopping.load(std::memory_order_acquire) && isSanePtr(ctrl) && isSanePtr(screenEvent)) {
        uint32_t const evType    = readField<uint32_t>(screenEvent, 0);
        uint8_t const  isPressed = readField<uint8_t>(screenEvent, 0x28);
        if (evType == 1u && isPressed != 0u) {
            uint32_t const            btnHash = readField<uint32_t>(screenEvent, 0x08);
            uintptr_t const           vt      = mc::stripTag(readField<uintptr_t>(ctrl, 0));
            AndroidGameAnchors const& a       = mDetourAnchors;

            if (a.vtableStartMenuScreenController != 0 && vt == mc::stripTag(a.vtableStartMenuScreenController)) {
                captureScreenModelFromController(ctrl, "startMenuEvent");
                if (btnHash == fnv1a32("button.playback_open_replays")) {
                    std::function<void()> cb;
                    {
                        std::lock_guard lock(mNativeUiCallbacksMutex);
                        cb = mNativeUiCallbacks.onOpenReplays;
                    }
                    if (cb) {
                        cb();
                    }
                    return 0x28u;
                }
            } else if (a.vtablePauseScreenController != 0 && vt == mc::stripTag(a.vtablePauseScreenController)) {
                captureScreenModelFromController(ctrl, "pauseEvent");
                if (mRecordControlsEnabled.load(std::memory_order_acquire)) {
                    if (btnHash == fnv1a32("button.playback_record_toggle")) {
                        std::function<NativeUiSnapshot()> queryFn;
                        std::function<void()>             toggleCb;
                        {
                            std::lock_guard lock(mNativeUiCallbacksMutex);
                            queryFn  = mNativeUiCallbacks.querySnapshot;
                            toggleCb = mNativeUiCallbacks.onRecordToggle;
                        }
                        NativeUiSnapshot const snap = queryFn ? queryFn() : NativeUiSnapshot{};
                        if (snap.recordState == NativeRecordUiState::Hidden) {
                            return 0x20u;
                        }
                        if (toggleCb) {
                            toggleCb();
                            leavePauseScreen(ctrl);
                        }
                        return 0x10u;
                    }
                    if (btnHash == fnv1a32("button.playback_record_finish")) {
                        std::function<void()> cb;
                        {
                            std::lock_guard lock(mNativeUiCallbacksMutex);
                            cb = mNativeUiCallbacks.onRecordFinish;
                        }
                        if (cb) {
                            cb();
                        }
                        leavePauseScreen(ctrl);
                        return 0x10u;
                    }
                    if (btnHash == fnv1a32("button.playback_record_cancel")) {
                        std::function<void()> cb;
                        {
                            std::lock_guard lock(mNativeUiCallbacksMutex);
                            cb = mNativeUiCallbacks.onRecordCancel;
                        }
                        if (cb) {
                            cb();
                        }
                        leavePauseScreen(ctrl);
                        return 0x10u;
                    }
                }
            }
        }
    }

    return orig ? orig(ctrl, screenEvent) : 0u;
}

bool AndroidGameRuntime::onScreenControllerBind4(
    void*       ctrl,
    void const* bindingName,
    uint32_t    bindingHash,
    void const* bindingNameOverride,
    void*       bag
) {
    DetourDepthGuard depthGuard(mActiveDetours);
    auto             orig = reinterpret_cast<ScBind4Fn>(loadOrigPtr(mOrigScBind4));

    enum class BindingTarget : uint8_t { None, PauseBool, HudBool, HudString };
    BindingTarget targetKind = BindingTarget::None;

    switch (bindingHash) {
    case fnv1a32("#playback_record_controls_visible"):
    case fnv1a32("#playback_record_active"):
    case fnv1a32("#playback_record_idle"):
    case fnv1a32("#playback_record_recording"):
    case fnv1a32("#playback_record_paused"):
        if (!mRecordControlsEnabled.load(std::memory_order_acquire)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        targetKind = BindingTarget::PauseBool;
        break;
    case fnv1a32("#playback_record_indicator_visible"):
    case fnv1a32("#playback_record_indicator_top_right_visible"):
    case fnv1a32("#playback_record_indicator_top_left_visible"):
    case fnv1a32("#playback_record_is_recording"):
    case fnv1a32("#playback_record_is_paused"):
        if (!mRecordControlsEnabled.load(std::memory_order_acquire)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        targetKind = BindingTarget::HudBool;
        break;
    case fnv1a32("#playback_hud_hidden"):
    case fnv1a32("#playback_hud_chat_hidden"):
    case fnv1a32("#playback_hud_boss_bar_hidden"):
    case fnv1a32("#playback_hud_title_hidden"):
    case fnv1a32("#playback_hud_scoreboard_hidden"):
    case fnv1a32("#playback_hud_action_bar_hidden"):
    case fnv1a32("#playback_hud_touch_movement_hidden"):
    case fnv1a32("#move_stick_visible"):
    case fnv1a32("#joystick_visibility_hidden"):
        if (!mHudVisibilityEnabled.load(std::memory_order_acquire)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        targetKind = BindingTarget::HudBool;
        break;
    case fnv1a32("#playback_record_status_text"):
    case fnv1a32("#playback_record_time_text"):
        if (!mRecordControlsEnabled.load(std::memory_order_acquire)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        targetKind = BindingTarget::HudString;
        break;
    default:
        return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
    }

    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(ctrl) || !isSanePtr(bindingNameOverride)
        || !isSanePtr(bag)) {
        return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
    }

    auto const* ov = reinterpret_cast<std::string const*>(bindingNameOverride);
    if (ov->empty() || ov->size() > 256u) {
        return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
    }

    AndroidGameAnchors const& a  = mDetourAnchors;
    uintptr_t const           vt = mc::stripTag(readField<uintptr_t>(ctrl, 0));

    if (targetKind == BindingTarget::PauseBool) {
        if (a.vtablePauseScreenController != 0 && vt != mc::stripTag(a.vtablePauseScreenController)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
    } else {
        if (a.vtableHudScreenController != 0 && vt != mc::stripTag(a.vtableHudScreenController)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
    }

    bool const isStringBinding = (targetKind == BindingTarget::HudString);
    if (isStringBinding ? !isCodePtrInImage(a.uiPropertyBagSetStringVa, a)
                        : !isCodePtrInImage(a.uiPropertyBagSetBoolVa, a)) {
        return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
    }

    std::function<NativeUiSnapshot()> queryFn;
    {
        std::lock_guard lock(mNativeUiCallbacksMutex);
        queryFn = mNativeUiCallbacks.querySnapshot;
    }
    NativeUiSnapshot const snap = queryFn ? queryFn() : NativeUiSnapshot{};

    if (isStringBinding) {
        std::string const& strVal =
            (bindingHash == fnv1a32("#playback_record_status_text")) ? snap.statusText : snap.timeText;
        reinterpret_cast<UiPropertyBagSetStringFn>(mc::stripTag(a.uiPropertyBagSetStringVa))(
            bag,
            ov->c_str(),
            ov->size(),
            &strVal
        );
        return true;
    }

    bool val = false;
    switch (bindingHash) {
    case fnv1a32("#playback_record_controls_visible"):
        val = (snap.recordState != NativeRecordUiState::Hidden);
        break;
    case fnv1a32("#playback_record_active"):
        val = core::ui::isRecordingActiveState(snap.recordState);
        break;
    case fnv1a32("#playback_record_idle"):
        val = (snap.recordState == NativeRecordUiState::Idle);
        break;
    case fnv1a32("#playback_record_recording"):
    case fnv1a32("#playback_record_is_recording"):
        val = (snap.recordState == NativeRecordUiState::Recording);
        break;
    case fnv1a32("#playback_record_paused"):
    case fnv1a32("#playback_record_is_paused"):
        val = (snap.recordState == NativeRecordUiState::Paused);
        break;
    case fnv1a32("#playback_record_indicator_visible"):
        val = core::ui::isRecordingIndicatorVisible(snap.recordState, snap.indicatorPos, snap.thumbnailPending);
        break;
    case fnv1a32("#playback_record_indicator_top_right_visible"):
        val = core::ui::isRecordingIndicatorVisibleAt(
            snap.recordState,
            snap.indicatorPos,
            NativeIndicatorPos::TopRight,
            snap.thumbnailPending
        );
        break;
    case fnv1a32("#playback_record_indicator_top_left_visible"):
        val = core::ui::isRecordingIndicatorVisibleAt(
            snap.recordState,
            snap.indicatorPos,
            NativeIndicatorPos::TopLeft,
            snap.thumbnailPending
        );
        break;
    case fnv1a32("#playback_hud_hidden"):
        val = snap.wholeHudHidden;
        break;
    case fnv1a32("#playback_hud_chat_hidden"):
        val = snap.chatHidden;
        break;
    case fnv1a32("#playback_hud_boss_bar_hidden"):
        val = snap.bossBarHidden;
        break;
    case fnv1a32("#playback_hud_title_hidden"):
        val = snap.titleHidden;
        break;
    case fnv1a32("#playback_hud_scoreboard_hidden"):
        val = snap.scoreboardHidden;
        break;
    case fnv1a32("#playback_hud_action_bar_hidden"):
        val = snap.actionBarHidden;
        break;
    case fnv1a32("#playback_hud_touch_movement_hidden"):
        val = snap.touchMovementHidden;
        break;
    case fnv1a32("#move_stick_visible"):
        if (!snap.touchMovementHidden) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        val = false;
        break;
    case fnv1a32("#joystick_visibility_hidden"):
        if (!snap.touchMovementHidden) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        val = true;
        break;
    default:
        break;
    }

    reinterpret_cast<UiPropertyBagSetBoolFn>(mc::stripTag(a.uiPropertyBagSetBoolVa))(
        bag,
        ov->c_str(),
        ov->size(),
        &val
    );
    return true;
}

// Container lifetime

bool AndroidGameRuntime::isContainerKeepOpenInstalled() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mContainerKeepOpenHooked.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isContainerKeepOpenAvailable() const noexcept {
    return isContainerKeepOpenInstalled() && mUpdateHooked.load(std::memory_order_acquire)
        && isSanePtr(mClientInstance.load(std::memory_order_acquire));
}

bool AndroidGameRuntime::setContainerKeepOpen(bool enable) {
    std::lock_guard lock(mContainerKeepOpenMutex);
    bool const      enabled = enable && installContainerKeepOpenLocked() && isContainerKeepOpenAvailable();
    mContainerKeepOpenEnabled.store(enabled, std::memory_order_release);
    presentationHooks.previewEnabled = enabled;
    return enabled == enable;
}

bool AndroidGameRuntime::installContainerKeepOpenLocked() {
    if (isContainerKeepOpenInstalled()) return true;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire) || !mHookOwner)
        return false;
    auto const& vas = mDetourAnchors.containerIsStillValidVas;
    if (vas.empty() || vas.size() > kMaxContainerKeepOpenHooks) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: unsupported container keep-open target count {}",
            vas.size()
        );
        return false;
    }
    for (size_t i = 0; i < vas.size(); ++i) {
        std::atomic<bool> slotHooked{false};
        if (!installDetour(
                vas[i],
                mDetourAnchors,
                kContainerIsStillValidTrampolines[i],
                mOrigContainerIsStillValid[i],
                mHookOwner->containerIsStillValidHooks[i],
                slotHooked,
                "ContainerScreenController::_isStillValid"
            )) {
            releaseContainerKeepOpenLocked();
            return false;
        }
        mHookedContainerIsStillValidVa[i] = vas[i];
        ++mContainerKeepOpenHookCount;
    }
    if (mStopping.load(std::memory_order_acquire)) {
        releaseContainerKeepOpenLocked();
        return false;
    }
    mContainerKeepOpenHooked.store(true, std::memory_order_release);
    return true;
#else
    return false;
#endif
}

void AndroidGameRuntime::releaseContainerKeepOpen() {
    std::lock_guard lock(mContainerKeepOpenMutex);
    releaseContainerKeepOpenLocked();
}

void AndroidGameRuntime::releaseContainerKeepOpenLocked() {
    mContainerKeepOpenEnabled.store(false, std::memory_order_release);
    presentationHooks.previewEnabled = false;
    mContainerKeepOpenHooked.store(false, std::memory_order_release);
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (mHookOwner) {
        for (size_t i = 0; i < mContainerKeepOpenHookCount; ++i) {
            mHookOwner->containerIsStillValidHooks[i].reset();
        }
    }
#endif
    mHookedContainerIsStillValidVa.fill(0);
    mContainerKeepOpenHookCount = 0;
}

uint64_t AndroidGameRuntime::containerKeepOpenOverrides() const noexcept {
    return mContainerKeepOpenOverrides.load(std::memory_order_relaxed);
}

bool AndroidGameRuntime::onContainerIsStillValid(size_t index, void* ctrl) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (index >= kMaxContainerKeepOpenHooks) {
        return false;
    }
    auto orig = reinterpret_cast<ContainerIsStillValidFn>(loadOrigPtr(mOrigContainerIsStillValid[index]));
    if (!orig) {
        return false;
    }
    bool const valid = orig(ctrl);
    if (!valid && !mStopping.load(std::memory_order_acquire)
        && mContainerKeepOpenEnabled.load(std::memory_order_acquire)) {
        mContainerKeepOpenOverrides.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return valid;
}

// Export viewport and render submission

bool AndroidGameRuntime::configureExportRenderSize(uint32_t width, uint32_t height) {
    int const limit = AndroidEglOverlay::instance().maxRenderTargetSize();
    if (width == 0u || height == 0u || width > 16384u || height > 16384u
        || (limit > 0 && std::max(width, height) > static_cast<uint32_t>(limit))) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: invalid export render size {}x{}",
            width,
            height
        );
        return false;
    }
    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard lock(mBgfxResizeMutex);
    if (mStopping.load(std::memory_order_acquire) || mExportRenderRestorePending.load(std::memory_order_acquire)) {
        return false;
    }
    if (!mUpdateHooked.load(std::memory_order_acquire)) return false;
    if (!mBgfxResizeHooked.load(std::memory_order_acquire)
        || !mBgfxGlContextResizeHooked.load(std::memory_order_acquire)) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        AndroidGameAnchors anchorsCopy;
        bool               initialized = false;
        {
            std::lock_guard lifecycleLock(mLifecycleMutex);
            initialized = mInitialized;
            anchorsCopy = mDetourAnchors;
        }
        if (!initialized || mStopping.load(std::memory_order_acquire) || !anchorsCopy.bgfxOffscreenExportReady()
            || !anchorsCopy.exportViewportReady() || !mHookOwner) {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: offscreen export anchors or runtime not ready"
            );
            return false;
        }
        if (!mBgfxResizeHooked.load(std::memory_order_acquire)
            && !installDetour(
                anchorsCopy.bgfxGlSubmitVa,
                anchorsCopy,
                hookEntry<&AndroidGameRuntime::bgfxGlSubmitDetour>(),
                mOrigBgfxGlSubmit,
                mHookOwner->bgfxGlSubmitHook,
                mBgfxResizeHooked,
                "RendererContextGL::submit"
            )) {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook RendererContextGL::submit");
            return false;
        }
        if (!mBgfxGlContextResizeHooked.load(std::memory_order_acquire)
            && !installDetour(
                anchorsCopy.bgfxGlContextResizeVa,
                anchorsCopy,
                hookEntry<&AndroidGameRuntime::bgfxGlContextResizeDetour>(),
                mOrigBgfxGlContextResize,
                mHookOwner->bgfxGlContextResizeHook,
                mBgfxGlContextResizeHooked,
                "GlContext::resize"
            )) {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook GlContext::resize");
            return false;
        }
#else
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: bgfx export resize hook unavailable without preloader hook backend"
        );
        return false;
#endif
    }

    mSuppressGlContextResize.store(true, std::memory_order_release);
    mExportFboReleasePending.store(false, std::memory_order_release);
    mExportRestoreSuppressFrames.store(0, std::memory_order_release);
    mLastExportSubmitFrameW.store(0, std::memory_order_relaxed);
    mLastExportSubmitFrameH.store(0, std::memory_order_relaxed);
    mExportFboWarned.store(false, std::memory_order_release);
    mExportRenderWidth.store(width, std::memory_order_release);
    mExportRenderHeight.store(height, std::memory_order_release);
    enqueueGameTask([this, width, height](void* ci) { applyExportViewport(ci, width, height); });
    return true;
}

void AndroidGameRuntime::restoreExportRenderSize() {
    std::unique_lock lock(mBgfxResizeMutex);
    if (!isExportRenderSizeActive() && !hasPendingExportViewportRestore()
        && !mExportRenderRestorePending.load(std::memory_order_acquire))
        return;
    if (isExportRenderSizeActive()) mExportFboReleasePending.store(true, std::memory_order_release);
    mExportRenderWidth.store(0u, std::memory_order_release);
    mExportRenderHeight.store(0u, std::memory_order_release);
    mLastExportSubmitFrameW.store(0, std::memory_order_relaxed);
    mLastExportSubmitFrameH.store(0, std::memory_order_relaxed);
    mExportRestoreSuppressFrames.store(8, std::memory_order_release);
    // A cancelled export may never have reached the game thread to save a viewport.
    if (!hasPendingExportViewportRestore()) return;
    mExportRenderRestorePending.store(true, std::memory_order_release);
    if (isOnGameThread()) {
        lock.unlock();
        applyExportViewport(mClientInstance.load(std::memory_order_acquire), 0, 0);
    } else {
        enqueueGameTask([this](void* ci) { applyExportViewport(ci, 0, 0); }, false, true);
    }
}

void AndroidGameRuntime::applyExportViewport(void* ci, uint32_t width, uint32_t height) {
    bool const restore = width == 0 || height == 0;
    if (restore) {
        if (!hasPendingExportViewportRestore() || !mExportRenderRestorePending.load(std::memory_order_acquire)) return;
    } else if (!isExportRenderSizeActive()) {
        return;
    }
    auto const& a  = mDetourAnchors;
    void* const mg = getMinecraftGamePtr(ci, a);
    if (!mg) return;
    using SetSize     = void (*)(void*, int, int);
    using GetViewport = AndroidViewportInfo const* (*)(void*);
    using SetViewport = void (*)(void*, AndroidViewportInfo const*);
    auto const setRenderingSize =
        reinterpret_cast<SetSize>(resolveInstanceVtableFn(mg, a.mgSetRenderingSizeSlot, a.mgSetRenderingSizeVa, a));
    auto const setUiSize = resolveInstanceVtableFn(mg, a.mgSetUiSizeSlot, a.mgSetUiSizeVa, a);
    auto const setViewport =
        reinterpret_cast<SetViewport>(resolveInstanceVtableFn(ci, a.ciSetViewportInfoSlot, a.ciSetViewportInfoVa, a));
    if (!setRenderingSize || !setUiSize || !setViewport) return;
    auto const applySize = [&](int w, int h, AndroidViewportInfo const& vp) {
        setRenderingSize(mg, w, h);
        if (a.mgSetUiSizeTakesScale) {
            using SetSizeWithScale = void (*)(void*, int, int, float);
            reinterpret_cast<SetSizeWithScale>(setUiSize)(mg, w, h, 0.0f);
        } else {
            reinterpret_cast<SetSize>(setUiSize)(mg, w, h);
        }
        setViewport(ci, &vp);
    };
    if (restore) {
        applySize(mExportRestoreWidth, mExportRestoreHeight, mSavedExportViewport);
        std::lock_guard lock(mBgfxResizeMutex);
        mExportRenderRestorePending.store(false, std::memory_order_release);
        mExportViewportSaved.store(false, std::memory_order_release);
        return;
    }
    if (!hasPendingExportViewportRestore()) {
        auto const getViewport = reinterpret_cast<GetViewport>(
            resolveInstanceVtableFn(ci, a.ciGetViewportInfoSlot, a.ciGetViewportInfoVa, a)
        );
        auto const* vp = getViewport ? getViewport(ci) : nullptr;
        if (!isSanePtr(vp)) return;
        auto const saved       = readField<AndroidViewportInfo>(vp, 0);
        auto const restoreSize = [](float size, int fallback) {
            return std::isfinite(size) && size >= 1.0f && static_cast<double>(size) <= std::numeric_limits<int>::max()
                     ? static_cast<int>(size)
                     : fallback;
        };
        auto&     overlay    = AndroidEglOverlay::instance();
        int const surfaceW   = overlay.surfaceWidth();
        int const surfaceH   = overlay.surfaceHeight();
        mExportRestoreWidth  = surfaceW > 0 ? surfaceW : restoreSize(saved.sizeX, 0);
        mExportRestoreHeight = surfaceH > 0 ? surfaceH : restoreSize(saved.sizeY, 0);
        if (mExportRestoreWidth < 1 || mExportRestoreHeight < 1) return;
        {
            // Serialize publication with cancellation and shutdown, without locking across native calls.
            std::lock_guard lock(mBgfxResizeMutex);
            if (mStopping.load(std::memory_order_acquire) || !isExportRenderSizeActive()) return;
            mSavedExportViewport = saved;
            mExportViewportSaved.store(true, std::memory_order_release);
        }
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: saved viewport size=({}, {}) offset=({}, {}) depth=({}, {}) surface={}x{} "
            "target={}x{}",
            saved.sizeX,
            saved.sizeY,
            saved.offsetX,
            saved.offsetY,
            saved.minDepth,
            saved.maxDepth,
            surfaceW,
            surfaceH,
            width,
            height
        );
    }
    AndroidViewportInfo const exportVp{
        static_cast<float>(width),
        static_cast<float>(height),
        0,
        0,
        mSavedExportViewport.minDepth,
        mSavedExportViewport.maxDepth
    };
    applySize(static_cast<int>(width), static_cast<int>(height), exportVp);
}

void AndroidGameRuntime::reapplyExportViewportOnGameThread(void* ci) {
    if (!isExportRenderSizeActive() || !hasPendingExportViewportRestore() || !isSanePtr(ci)) return;
    uint32_t const targetW = mExportRenderWidth.load(std::memory_order_acquire);
    uint32_t const targetH = mExportRenderHeight.load(std::memory_order_acquire);
    if (!targetW || !targetH) return;
    auto const& a     = mDetourAnchors;
    using SetViewport = void (*)(void*, AndroidViewportInfo const*);
    auto const setViewport =
        reinterpret_cast<SetViewport>(resolveInstanceVtableFn(ci, a.ciSetViewportInfoSlot, a.ciSetViewportInfoVa, a));
    if (!setViewport) return;
    AndroidViewportInfo const vp{
        static_cast<float>(targetW),
        static_cast<float>(targetH),
        0.0f,
        0.0f,
        mSavedExportViewport.minDepth,
        mSavedExportViewport.maxDepth
    };
    setViewport(ci, &vp);
}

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
struct PreviewFrameSnapshot {
    bool                 joined, exportTimeline, simPaused, levelPaused, previewPaused, seekPending;
    int                  tick{-1};
    bool                 following, parked;
    std::optional<float> partialTickOverride;
    core::replay::EntityPoseSampler entityPoseSampler;
    bool                 previewFreeView{false};
    float                playbackSpeed{1.0f};
    std::optional<float> clockPartial{};
};

PreviewFrameSnapshot readPreviewFrame(game::Context& c) {
    std::lock_guard lock(c.mutex);
    auto const& camera = c.presentation.camera;
    PreviewFrameSnapshot frame{
        c.simulation.joined,
        c.simulation.exportTimeline,
        c.simulation.paused,
        c.simulation.levelPaused,
        false,
        true,
        -1,
        c.presentation.observer.followActive,
        camera.mode == game::CameraMode::Override && camera.pose.has_value(),
        c.presentation.environment.partialTickOverride,
        c.entityPoseSampler
    };
    if (frame.joined && !frame.exportTimeline && c.editorContext) {
        auto const snap       = c.editorContext->snapshot();
        frame.tick            = snap.currentTick;
        frame.playbackSpeed   = snap.playbackSpeed;
        frame.clockPartial    = c.editorContext->previewPartialTick();
        frame.previewFreeView = snap.previewFreeView;
        frame.previewPaused   = snap.paused;
        frame.seekPending     = c.seekPending.value_or(true) || snap.seekPending;
    }
    return frame;
}

struct ScopedFramePartial {
    explicit ScopedFramePartial(float value) : previous(presentationHooks.partialTick.exchange(value)) {}
    ~ScopedFramePartial() { presentationHooks.partialTick.store(previous); }
    float const previous;
};

keyframe::CameraTimelineRenderContextHandle previewFrame(PreviewFrameSnapshot const& frame, bool paused, float partial) {
    constexpr auto source = keyframe::CameraTimelineSource::Preview;
    if (!core::replay::canSamplePreview(
            frame.tick, paused, frame.seekPending, frame.following, frame.previewFreeView, keyframe::hasCameraTimeline(source)
        )) return {};
    auto const time = core::replay::ReplayPlaybackClock::cameraSample(frame.tick, partial);
    if (!time) return {};
    auto sample = keyframe::sampleCameraTimeline(source, *time);
    if (!sample || !core::camera::isFiniteCameraState(sample->state)) return {};
    static std::atomic_uint64_t serial{};
    return keyframe::publishCameraTimelineRenderContext(
        {*time, source, 0, std::move(sample), {}, serial.fetch_add(1, std::memory_order_relaxed) + 1}
    );
}
} // namespace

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
        static thread_local core::replay::PreviewPartialState pausedPartialState;
        static thread_local core::replay::PreviewPartialState pausedCameraPartialState;
        bool const  onGame        = isOnGameThread();
        float const nativePartial = partialTick;
        bool const active   = !isStopping() && isInWorld();
        uint64_t const poseGen = keyframe::previewPoseGeneration();
        auto const existing = keyframe::currentCameraTimelineRenderContext();
        auto frame          = (active && onGame) ? readPreviewFrame(game::activeContext()) : PreviewFrameSnapshot{};
        bool const preview  = active && onGame && frame.joined && !frame.exportTimeline;
        bool const worldPaused  = core::replay::isPreviewPaused(frame.simPaused, frame.levelPaused, frame.previewPaused);
        bool const cameraPaused = core::replay::isCameraPreviewPaused(frame.simPaused, frame.previewPaused);
        keyframe::CameraTimelineRenderContextHandle context;
        if (!preview) {
            pausedPartialState.reset();
            pausedCameraPartialState.reset();
            if (float const alpha = presentationHooks.partialTick.load(); active && alpha >= 0) partialTick = alpha;
        } else {
            auto const seekGeneration = core::replay::ReplayCameraController::previewSeekFinishCount();
            partialTick = core::replay::resolvePreviewPartial(
                pausedPartialState, nativePartial, frame.partialTickOverride, worldPaused, frame.parked,
                frame.seekPending, seekGeneration
            );
            float const cameraPartial = core::replay::resolveCameraPreviewPartial(
                pausedCameraPartialState, nativePartial, frame.partialTickOverride, cameraPaused, frame.parked,
                frame.seekPending, seekGeneration, worldPaused, frame.playbackSpeed, frame.clockPartial
            );
            if (!existing && mCameraRenderEnabled.load(std::memory_order_acquire)
                && mReplayWorldJoined.load(std::memory_order_acquire)) {
                context = previewFrame(frame, cameraPaused, cameraPartial);
            }
        }
        std::optional<core::replay::ReplaySampleTime> entityTime;
        if (preview && !frame.seekPending) {
            entityTime = core::replay::ReplayPlaybackClock::entitySample(frame.tick, partialTick);
            if (!entityTime && frame.following)
                entityTime = core::replay::ReplayPlaybackClock::cameraSample(frame.tick, partialTick);
        }
        std::optional<keyframe::CameraRenderState> renderCameraPose;
        auto const& renderContext = context ? context : existing;
        if (renderContext && renderContext->sample && core::camera::isFiniteCameraState(renderContext->sample->state))
            renderCameraPose = renderContext->sample->state;
        else if (mCameraOverrideActive.load(std::memory_order_acquire))
            renderCameraPose = mc::readCameraOverride(*this);
        auto const render = [&] {
            std::optional<ScopedFramePartial> scope;
            if (preview) {
                // Live frameAlpha equals nativePartial; keep it for resolveReplayTimeOfDay's daylight fraction.
                // Paused replay or invalid native input publishes the resolved partial to all alpha hooks.
                scope.emplace(worldPaused || !std::isfinite(nativePartial) ? partialTick : -1.0f);
            }
            auto* ci = mClientInstance.load(std::memory_order_acquire);
            ScopedEntityRenderPose entityPoseScope(*this, ci, entityTime, worldPaused, frame.entityPoseSampler);
            ScopedObserverRenderPose observerPoseScope(*this, ci, renderCameraPose);
            orig(gr, partialTick);
        };
        if (!existing) keyframe::setPreviewCameraApplied(static_cast<bool>(context));
        if (context) {
            auto const& pose = context->sample->state;
            if (mCameraOverrideActive.load(std::memory_order_acquire)) {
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
            if (!isStopping()) keyframe::setLastPreviewPose(pose, poseGen);
            keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Preview, context);
        } else {
            render();
        }
        if (!mStopping.load() && isInWorld()) game::completeNativeScene(game::activeContext());
    }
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
    if (external) {
        if (orig) orig(ci, nTick, maxTick);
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
    if (orig) orig(ci, nTick, maxTick);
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

// Sound capture and non-real-time updates

SoundSystemFmodTargets AndroidGameRuntime::soundSystemFmodTargets() const noexcept {
    std::lock_guard lock(mLifecycleMutex);
    auto const&     a = mAnchors;
    if (!mInitialized || mStopping.load(std::memory_order_acquire) || !a.mcpeFound || !a.loadBias) return {};
    // Live anchors already include the loaded image's bias.
    auto target = [&](uintptr_t va) -> uintptr_t { return isCodePtrInImage(va, a) ? mc::stripTag(va) : 0; };
    return {
        target(a.ssfUpdateVa),
        target(a.ssfUpdateThunkVa),
        target(a.ssfEnableVa),
        target(a.ssfSetOutputDeviceVa),
        target(a.ssfStreamPauseVa),
        target(a.ssfLoadFromMemoryVa),
        a.ssfFmodSystemOff,
        a.ssfEnabledOff,
    };
}

bool AndroidGameRuntime::onSsfLoadFromMemory(void* ssf, void const* corePath, char const* data, uint64_t size) {
    DetourDepthGuard depthGuard(mActiveDetours);
    auto const       orig = reinterpret_cast<SsfLoadFromMemoryFn>(loadOrigPtr(mOrigSsfLoadFromMemory));
    if (!orig) return false;
    auto const session = worldSessionId();
    bool const loaded  = orig(ssf, corePath, data, size);
    auto const* cleanPath = reinterpret_cast<std::string const*>(mc::stripTag(corePath));
    if (!session || !isSanePtr(cleanPath) || mStopping.load() || mReplayIsolationActive.load()) return loaded;
    try {
        // Core::Path starts with a libc++ string. Own both borrowed inputs until playAt.
        constexpr size_t maxBytes     = 16u * 1024u * 1024u;
        constexpr size_t maxPathBytes = 4096u;
        auto const& path = *cleanPath;
        if (path.empty() || path.size() > maxPathBytes) return loaded;
        std::lock_guard lock(mMemorySoundRecordMutex);
        if (!mMemorySoundRecordCallback || session != worldSessionId()) return loaded;
        std::erase_if(mPendingMemorySounds, [&](auto const& item) {
            return item.session != session || (item.system == ssf && item.path == path);
        });
        if (!loaded || !data || !size || size > maxBytes - path.size()) return loaded;
        size_t total = static_cast<size_t>(size) + path.size();
        for (auto const& item : mPendingMemorySounds) total += item.bytes.size() + item.path.size();
        while (total > maxBytes || mPendingMemorySounds.size() >= 64) {
            auto const& oldest = mPendingMemorySounds.front();
            total -= oldest.bytes.size() + oldest.path.size();
            mPendingMemorySounds.pop_front();
        }
        auto const* bytes = reinterpret_cast<uint8_t const*>(data);
        mPendingMemorySounds.push_back({ssf, session, path, {bytes, bytes + size}});
    } catch (...) {
        playback::log::warn(game::activeContext(), "AndroidGameRuntime: memory sound buffering failed");
    }
    return loaded;
}

uint64_t AndroidGameRuntime::onSsfPlayAt(
    void* ssf, void const* soundPath, void const* soundEvent, void const* eventName, uint64_t soundHandle,
    float x, float y, float z, float volume, float pitch, bool is3D, float minDistance, float maxDistance,
    bool useLegacyMaxDistance, bool isTTS, SsfServerSoundHandleOpt serverSoundHandle, int32_t loopCount,
    float volumeBase
) {
    DetourDepthGuard depthGuard(mActiveDetours);
    auto const orig = reinterpret_cast<SsfPlayAtFn>(loadOrigPtr(mOrigSsfPlayAt));
    if (!orig) return UINT64_MAX;
    auto const* cleanPath = reinterpret_cast<std::string const*>(mc::stripTag(soundPath));
    if (!mStopping.load() && isSanePtr(cleanPath)) {
        try {
            PendingMemorySound sound;
            MemorySoundRecordCallback cb;
            {
                std::lock_guard lock(mMemorySoundRecordMutex);
                auto& pending = mPendingMemorySounds;
                auto const it = std::find_if(pending.begin(), pending.end(), [&](auto const& item) {
                    return item.system == ssf && item.path == *cleanPath;
                });
                if (it != pending.end()) {
                    sound = std::move(*it);
                    pending.erase(it);
                    if (sound.session == worldSessionId() && !mReplayIsolationActive.load())
                        cb = mMemorySoundRecordCallback;
                }
            }
            if (cb) {
                // The shared Windows event stores the spatial flag and distances, but has no XYZ fields.
                game::MemorySoundEvent capture{
                    {}, sound.path, sound.bytes, is3D, minDistance, maxDistance, volume, pitch, useLegacyMaxDistance, isTTS
                };
                capture.guard.sessionId = sound.session;
                cb(capture);
            }
        } catch (...) {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: memory sound recording callback failed");
        }
    }
    return orig(
        ssf, soundPath, soundEvent, eventName, soundHandle, x, y, z, volume, pitch, is3D, minDistance, maxDistance,
        useLegacyMaxDistance, isTTS, serverSoundHandle, loopCount, volumeBase
    );
}

bool AndroidGameRuntime::setFmodNrtHooksEnabled(bool enable) {
    if (!enable) {
        mFmodGateUpdateFloat.store(false, std::memory_order_release);
        mFmodGateSystemUpdate.store(false, std::memory_order_release);
        mFmodSkipStreamPauseWait.store(false, std::memory_order_release);
        std::lock_guard lock(mFmodNrtMutex);
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) {
            mHookOwner->ssfStreamPauseHook.reset();
            mHookOwner->ssfUpdateThunkHook.reset();
            mHookOwner->ssfUpdateHook.reset();
        }
#endif
        mSsfStreamPauseHooked.store(false, std::memory_order_release);
        mSsfUpdateThunkHooked.store(false, std::memory_order_release);
        mSsfUpdateHooked.store(false, std::memory_order_release);
        mFmodNrtHooked.store(false, std::memory_order_release);
        return true;
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard lock(mFmodNrtMutex);
    if (mFmodNrtHooked.load(std::memory_order_acquire)) {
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
        mHookOwner->ssfStreamPauseHook.reset();
        mHookOwner->ssfUpdateThunkHook.reset();
        mHookOwner->ssfUpdateHook.reset();
        mSsfStreamPauseHooked.store(false, std::memory_order_release);
        mSsfUpdateThunkHooked.store(false, std::memory_order_release);
        mSsfUpdateHooked.store(false, std::memory_order_release);
        mFmodNrtHooked.store(false, std::memory_order_release);
    };

    bool const updateOk = mSsfUpdateHooked.load(std::memory_order_acquire)
                       || installDetour(
                              anchorsCopy.ssfUpdateVa,
                              anchorsCopy,
                              hookEntry<&ssfUpdateDetour>(),
                              mOrigSsfUpdate,
                              mHookOwner->ssfUpdateHook,
                              mSsfUpdateHooked,
                              "SoundSystemFMOD::update"
                       );
    bool const thunkOk = mSsfUpdateThunkHooked.load(std::memory_order_acquire)
                      || installDetour(
                             anchorsCopy.ssfUpdateThunkVa,
                             anchorsCopy,
                             hookEntry<&ssfUpdateThunkDetour>(),
                             mOrigSsfUpdateThunk,
                             mHookOwner->ssfUpdateThunkHook,
                             mSsfUpdateThunkHooked,
                             "SoundSystemFMOD::updateThunk"
                      );
    bool const streamPauseOk = mSsfStreamPauseHooked.load(std::memory_order_acquire)
                            || installDetour(
                                   anchorsCopy.ssfStreamPauseVa,
                                   anchorsCopy,
                                   hookEntry<&ssfStreamPauseDetour>(),
                                   mOrigSsfStreamPause,
                                   mHookOwner->ssfStreamPauseHook,
                                   mSsfStreamPauseHooked,
                                   "SoundSystemFMOD::streamPause"
                            );

    if (updateOk && thunkOk && streamPauseOk) {
        mFmodNrtHooked.store(true, std::memory_order_release);
        playback::log::info(game::activeContext(), "AndroidGameRuntime: installed SoundSystemFMOD NRT hooks");
        return true;
    }

    playback::log::warn(
        game::activeContext(),
        "AndroidGameRuntime: FMOD NRT hooks incomplete (update={}, updateThunk={}, streamPause={}); rolling back",
        updateOk,
        thunkOk,
        streamPauseOk
    );
    rollback();
    return false;
#else
    playback::log::warn(
        game::activeContext(),
        "AndroidGameRuntime: FMOD NRT hooks unavailable without preloader hook backend"
    );
    return false;
#endif
}

bool AndroidGameRuntime::isFmodNrtHooksInstalled() const noexcept {
    playback::audio::hooks::FmodCallScope scope;
    return scope && playback::audio::hooks::origUpdateFn() != nullptr
        && playback::audio::hooks::origUpdateFloatFn() != nullptr;
}

void AndroidGameRuntime::setFmodGateUpdateFloat(bool gate) noexcept {
    mFmodGateUpdateFloat.store(gate, std::memory_order_release);
}

void AndroidGameRuntime::setFmodGateSystemUpdate(bool gate) noexcept {
    mFmodGateSystemUpdate.store(gate, std::memory_order_release);
}

void AndroidGameRuntime::setFmodSkipStreamPauseWait(bool skip) noexcept {
    mFmodSkipStreamPauseWait.store(skip, std::memory_order_release);
}

void* AndroidGameRuntime::currentSoundSystemFmod() const noexcept {
    return mSoundSystemFmod.load(std::memory_order_acquire);
}

void* AndroidGameRuntime::currentFmodSystem() const noexcept { return mFmodSystem.load(std::memory_order_acquire); }

bool AndroidGameRuntime::isSoundSystemFmodEnabled() const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    void* const   ssf = mSoundSystemFmod.load(std::memory_order_acquire);
    int32_t const off = mDetourAnchors.ssfEnabledOff;
    if (!isSanePtr(ssf) || off < 0) {
        return false;
    }
    return readField<uint8_t>(ssf, off) != 0u;
}

bool AndroidGameRuntime::driveSoundSystemFmodUpdate(float dt) noexcept {
    TrampolineLease lease;
    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    void* const ssf  = mSoundSystemFmod.load(std::memory_order_acquire);
    auto const  orig = reinterpret_cast<SsfUpdateFn>(loadOrigPtr(mOrigSsfUpdate));
    if (!isSanePtr(ssf) || orig == nullptr) {
        return false;
    }
    FmodDriveScopeGuard const driveGuard;
    orig(ssf, dt);
    return true;
}

int AndroidGameRuntime::driveFmodSystemUpdate() noexcept {
    TrampolineLease lease;
    if (mStopping.load(std::memory_order_acquire)) {
        return -1;
    }
    void* const ssf  = mSoundSystemFmod.load(std::memory_order_acquire);
    auto const  orig = reinterpret_cast<SsfUpdateThunkFn>(loadOrigPtr(mOrigSsfUpdateThunk));
    if (!isSanePtr(ssf) || orig == nullptr) {
        return -1;
    }
    FmodDriveScopeGuard const driveGuard;
    return orig(ssf);
}

void AndroidGameRuntime::captureSoundSystemFmod(void* ssf) noexcept {
    if (!isSanePtr(ssf)) {
        return;
    }
    mSoundSystemFmod.store(ssf, std::memory_order_release);
    int32_t const sysOff = mDetourAnchors.ssfFmodSystemOff;
    if (sysOff >= 0) {
        void* const fmodSys = readField<void*>(ssf, sysOff);
        mFmodSystem.store(isSanePtr(fmodSys) ? fmodSys : nullptr, std::memory_order_release);
    }
}

void AndroidGameRuntime::onSsfUpdate(void* ssf, float dt) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire)) {
        captureSoundSystemFmod(ssf);
        if (mFmodGateUpdateFloat.load(std::memory_order_acquire) && !gDrivingFmodNrtUpdate) {
            return;
        }
    }

    auto orig = reinterpret_cast<SsfUpdateFn>(loadOrigPtr(mOrigSsfUpdate));
    if (orig) {
        orig(ssf, dt);
    }
}

int AndroidGameRuntime::onSsfUpdateThunk(void* ssf) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire)) {
        captureSoundSystemFmod(ssf);
        if (mFmodGateSystemUpdate.load(std::memory_order_acquire) && !gDrivingFmodNrtUpdate) {
            return 0;
        }
    }

    auto orig = reinterpret_cast<SsfUpdateThunkFn>(loadOrigPtr(mOrigSsfUpdateThunk));
    return orig ? orig(ssf) : 0;
}

uintptr_t AndroidGameRuntime::onSsfStreamPause(void* ssf, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && mFmodSkipStreamPauseWait.load(std::memory_order_acquire)) {
        return 0;
    }

    auto orig = reinterpret_cast<SsfStreamPauseFn>(loadOrigPtr(mOrigSsfStreamPause));
    return orig ? orig(ssf, a1, a2, a3) : 0;
}

} // namespace playback::platform::android

#include "playback/platform/android/mc/AndroidCapabilityProbe.h"
namespace playback::platform::android::mc {
bool cameraRollAvailable() noexcept {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto const& rt = AndroidGameRuntime::instance();
    // UI traits run on the render thread; avoid taking the runtime lifecycle mutex here.
    if (rt.isStopping() || !detail::presentationHooks.setup || !rt.isCameraRenderInstalled()) return false;
    auto const& a = rt.anchors();
    return a.hasCameraRollAnchors() && a.cameraUpdateVa;
#else
    return false;
#endif
}

bool particleSuppressionAvailable() noexcept {
    return detail::presentationHooks.particleRenderHooked && !AndroidGameRuntime::instance().isStopping();
}
} // namespace playback::platform::android::mc

namespace playback::game {
namespace {
const char* chunkPrerequisite(auto& rt) {
    if (!rt.hasChunkSourceBinding()) return "Chunk source unavailable";
    if (!rt.hasChunkDirtyBinding()) return "Chunk dirty notification unavailable";
    if (!rt.hasSubChunkRequestBinding()) return "Subchunk request manager unavailable";
    if (!rt.isPacketReplayReady()) return "Packet replay not ready";
    return nullptr;
}

const char* snapshotPrerequisite(auto& rt) {
    if (auto error = rt.anchors().worldSnapshotAnchorError()) return error;
    if (!rt.mcDeleteFn()) return "mcDeleteFn unavailable";
    if (!rt.mcNewFn()) return "mcNewFn unavailable";
    if (!rt.isPacketCodecReady()) return "packetCodec unavailable";
    if (!rt.hasChunkSourceBinding()) return "Chunk source unavailable";
    if (!rt.hasRegistryBinding()) return "Registry capture unavailable";
    if (!rt.hasDimensionProfileBinding()) return "Dimension profiles unavailable";
    if (!rt.hasActorEnumerationBinding()) return "Actor enumeration unavailable";
    if (!rt.hasWorldSnapshotBinding()) return "World snapshot serialization unavailable";
    return nullptr;
}

mc::AndroidStartupProbeInput measureCapabilities([[maybe_unused]] Context& ctx, mc::RefreshReason reason) {
    mc::AndroidStartupProbeInput input;
    input.reason      = reason;
    input.gameVersion = Version;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    input.preloaderBackendAvailable = true;
    const auto& rt                  = platform::android::AndroidGameRuntime::instance();
    const auto  st                  = rt.status();
    const auto& anchors             = rt.anchors();
    input.majorLine                 = anchors.majorLine;
    input.buildIdHex                = anchors.buildIdHex;

    input.initialized           = rt.isInitialized();
    input.stopping              = rt.isStopping();
    input.anchorsResolved       = st.anchorsResolved;
    input.hasClientInstance     = st.hasClient;
    input.hasScreenModel        = st.hasScreenModel;
    input.eglReady              = platform::android::AndroidEglOverlay::instance().isEglReady();
    input.resourcePackRepoReady = st.resourcePackRepoReady;
    input.fmodMixerAvailable    = audioCaptureAvailable();
    input.hasLevel = rt.isInWorld() && rt.worldSessionId() && activeContext().levelSession == rt.worldSessionId()
                  && activeContext().level.load();
    input.hasColumnStateAnchors = input.readColumnStateBound = columnStateReady(rt);
    input.hasPersistentChunkAnchors = anchors.hasChunkSerializationAnchors() && anchors.vtableBinaryStream;
    input.persistentChunkCodecReady = mc::persistentChunkCodecReady(rt);
    input.persistentChunksBound     = input.hasLevel && mc::persistentChunksBound(rt);
    input.hasItemRegistryAnchors = input.serializeItemRegistryBound = itemRegistryReady(rt);
    input.hasDefinitionInsertAnchors = definitionInsertReady(rt);
    input.hasRegistrationAnchors = registrationAnchorsReady(rt);
    input.installDimensionDefinitionBound = input.hasDefinitionInsertAnchors && rt.isPacketReplayReady()
                                         && activeContext().networkHandler.load();
    input.registerDimensionBound =
        input.hasRegistrationAnchors && input.installDimensionDefinitionBound && st.updateHooked && input.hasLevel;
    input.readDimensionDefinitionsBound = rt.isPacketCaptureReady();
    input.inventoryAndHudBound = rt.hasActorEnumerationBinding() && rt.isPacketCaptureReady();
    input.columnRetentionBound =
        rt.hasChunkSourceBinding() && input.readColumnStateBound && input.hasColumnStateAnchors;
    input.serverObserverFeetBound = rt.canChangeDimension();
    input.frameCaptureBound       = input.eglReady && rt.isExportClockHooksInstalled();
    input.exportClockBound        = rt.isOfflineRenderClockAvailable();
    input.offlineRenderBound      = input.exportClockBound && input.frameCaptureBound;
    input.fmodCaptureBound        = input.fmodMixerAvailable;
    input.nativeSpatialAudioReady = input.nativeSpatialAudioBound = spatialAudioAvailable();
    input.blockRaycastBound                                       = rt.hasBlockRaycastHooks();
    input.screenPreviewBound                                      = rt.hasScreenPreviewHooks();
    input.hasHideParticlesAnchors = anchors.hasParticleRenderHooks();
    input.particleRenderHooked    = platform::android::detail::presentationHooks.particleRenderHooked;
    input.hideParticlesBound      = input.particleRenderHooked;
    input.packetCaptureReady                                      = rt.isPacketCaptureReady();
    input.packetCodecReady                                        = rt.isPacketCodecReady();
    input.packEmbeddingReady                                      = rt.isPackEmbeddingReady();
    input.asyncExportBound = true;
    input.asyncExportReady = input.initialized && !input.stopping;
    input.packEmbeddingBound = input.packEmbeddingReady;
    input.packetReplayReady                                       = rt.isPacketReplayReady();
    input.persistentBlocksReady                                   = rt.hasPersistentBlockHooks();
    input.persistentItemsReady                                    = rt.hasPersistentItemHooks();
    input.hasPacketReplayAnchors                                  = anchors.hasPacketReplayHooks();
    input.hasPersistentBlockAnchors                               = anchors.hasPersistentBlockHooks();
    input.hasPersistentItemAnchors                                = anchors.hasPersistentItemHooks();
    input.hasParticleAgingAnchors                                 = anchors.particleEngineTickVa != 0;
    auto const& hooks                                             = platform::android::detail::presentationHooks;
    input.hasCameraRollAnchors       = anchors.hasCameraRollAnchors() && anchors.cameraUpdateVa != 0;
    input.cameraRollBound            = mc::cameraRollAvailable();
    input.hasFirstPersonHandsAnchors = anchors.hasFirstPersonHandsAnchors();
    input.firstPersonHandsBound      = input.hasFirstPersonHandsAnchors && hooks.hands;
    input.hasObserverSkinHudAnchors = anchors.hasObserverSkinHudAnchors() && anchors.hasActorEnumerationAnchors()
                                   && anchors.hasItemInUseComponentAnchors() && anchors.levelGetRuntimeEntityVa != 0;
    input.observerSkinHudBound = st.updateHooked && rt.hasActorEnumerationBinding() && input.hasObserverSkinHudAnchors
                              && platform::android::detail::observerBindingsReady(anchors);
    input.particleTickHooked         = hooks.particle;
    input.particleAgingBound         = input.hasParticleAgingAnchors && input.particleTickHooked;
    input.particleAgingReady         = input.particleAgingBound && input.initialized && !input.stopping;
    input.createPacketHooked                                      = st.createPacketHooked;

    input.hasClientTickAnchors       = anchors.ciUpdateVa != 0 && anchors.levelTickVa != 0;
    input.hasWorldLaunchAnchors      = anchors.hasWorldLaunchHooks();
    input.hasDimensionChangeAnchors  = anchors.hasDimensionTeleportHooks() && anchors.hasDimensionAckHooks();
    input.hasSubChunkDirectAnchors   = anchors.hasSubChunkDirectHooks();
    input.hasCoreCameraAnchors       = anchors.hasCoreCameraHooks();
    input.hasSolidSkyAnchors         = anchors.hasSolidSkyHooks();
    input.hasSeekFreezeAnchors       = anchors.hasSeekFreezeHooks();
    input.hasEntityRenderAnchors     = anchors.hasEntityRenderHooks();
    input.hasResourcePackRepoAnchors = anchors.hasResourcePackRepoHooks();
    input.hasFmodCaptureAnchors      = anchors.hasFullFmodExportHooks();
    input.hasExportClockAnchors      = anchors.hasExportFrameHooks();
    input.hasScreenPreviewAnchors    = anchors.hasScreenPreviewHooks();
    input.hasBlockRaycastAnchors     = anchors.hasBlockRaycastHooks();
    input.hasPacketCaptureAnchors    = anchors.hasPacketHooks();
    input.hasPacketCodecAnchors      = anchors.packets.hasAllPacketLayouts() && anchors.vtableBinaryStream != 0
                               && anchors.vtableReadOnlyBinaryStream != 0 && anchors.packetGetIdSlot >= 0
                               && anchors.packetReadSlot >= 0 && anchors.packetWriteSlot >= 0
                               && anchors.mcPacketsCreatePacketVa != 0;
    input.hasPackEmbeddingAnchors = anchors.hasResourcePackRepoHooks();

    input.updateHooked        = st.updateHooked;
    input.levelTickHooked     = st.levelTickHooked;
    input.serverSubTickHooked = st.serverSubTickHooked;
    input.loopbackSendHooked  = st.packetHooked;
    // World launch dispatches through update; session objects are checked separately.
    input.worldLaunchHooksInstalled =
        st.updateHooked && input.hasWorldLaunchAnchors && (!st.hasClient || !st.hasScreenModel || st.worldLaunchReady);
    input.cameraPosHooked            = rt.isCameraRenderInstalled();
    input.fovHooked                  = input.cameraPosHooked;
    input.solidSkyHooked             = rt.isSolidSkyHooked() && rt.isWorldEnvHooked();
    input.seekFreezeHooked           = rt.isSeekFreezeHooked();
    input.entityRenderHooksInstalled = rt.isEntityRenderHooksInstalled();
    input.containerKeepOpenAvailable = rt.isContainerKeepOpenAvailable();
    input.fmodHooksInstalled         = st.fmodNrtHooked;
    input.exportClockHooksInstalled  = rt.isExportClockHooksInstalled();
    input.mcUpdateGraphicsHooked     = rt.isMcUpdateGraphicsHooked();
    input.clientTickBound            = true;
    input.packetCaptureBound         = true;
    input.packetReplayBound          = true;
    input.worldLaunchBound           = true;
    input.dimensionChangeBound       = true;
    if (auto error = chunkPrerequisite(rt)) input.chunkInjectionPrereqError = error;
    else if (!rt.hasSubChunkDirectHooks()) input.chunkInjectionPrereqError = "Direct subchunk hooks unavailable";
    input.chunkInjectionBound     = input.chunkInjectionPrereqError.empty();
    input.hasWorldSnapshotAnchors = !anchors.worldSnapshotAnchorError();
    if (auto error = snapshotPrerequisite(rt)) input.worldSnapshotPrereqError = error;
    input.worldSnapshotBound            = input.hasWorldSnapshotAnchors && input.worldSnapshotPrereqError.empty();
    const bool actorTransform           = anchors.actorStateVectorOff >= 0 && anchors.actorRotationOff >= 0;
    input.hasEntityInterpolationAnchors = anchors.hasActorEnumerationAnchors() && anchors.levelFetchEntityVa
                                       && anchors.levelGetRuntimeEntityVa && actorTransform;
    if (!input.hasEntityInterpolationAnchors) input.entityInterpolationPrereqError = "Actor lookup anchors missing";
    else if (!rt.hasActorEnumerationBinding()) input.entityInterpolationPrereqError = "Actor enumeration unavailable";
    input.entityInterpolationBound = input.entityInterpolationPrereqError.empty();
    input.seekFreezeBound          = input.seekFreezeHooked;
    if (!input.hasCoreCameraAnchors) input.observerPosePrereqError = "Core camera anchors missing";
    else if (!actorTransform || !anchors.ciGetLocalPlayerVa)
        input.observerPosePrereqError = "Observer transform unavailable";
    else if (!input.cameraPosHooked) input.observerPosePrereqError = "Camera render hooks unavailable";
    input.observerPoseBound     = input.observerPosePrereqError.empty();
    PacketCaptureMode mode;
    {
        std::lock_guard lock(ctx.mutex);
        mode = ctx.mode;
    }
    bool const recording = mode == PacketCaptureMode::Recording || mode == PacketCaptureMode::Passive
                        || mode == PacketCaptureMode::Paused;
    if (recording) {
        input.hasPersistentBlockAnchors = input.hasPersistentItemAnchors = anchors.hasPersistentNbtExtractAnchors();
        // WorldCapture requests both packet families whenever either flag is set.
        bool const extract = mc::persistentItemExtractionReady(rt); // Includes the block palette and NBT writer.
        input.persistentBlocksReady = input.persistentBlocksBound = extract;
        input.persistentItemsReady = input.persistentItemsBound = extract;
    } else {
        input.persistentBlocksBound = input.persistentItemsBound = true;
    }
    input.solidSkyBound         = true;
    input.resourcePacksBound    = true;
    input.subjectHiddenBound    = rt.isSubjectHidingInstalled();
    input.memoryAudioReady      = memoryAudioAvailable();
    input.memoryAudioBound = input.memoryAudioReady;
    input.packetCodecBound = rt.isPacketCodecReady();
#else
    input.preloaderBackendAvailable = false;
#endif
    return input;
}

} // namespace
namespace client {
Status installEvents(Context& c, Events events) {
    if (!events.tick || !events.update || !events.packet || !events.sessionChanged || !events.capabilitiesChanged
        || !events.dimensionPending || !events.localViewSample || !events.memorySound)
        return failure(ErrorCode::InvalidArgument, "installEvents", "All eight handlers required");
    if (!runtime().isInitialized() || runtime().isStopping()) return unavailable("installEvents");
    auto slot = std::make_shared<Events>(std::move(events));
    {
        std::lock_guard lock(c.mutex);
        if (c.events) return failure(ErrorCode::Busy, "installEvents", "Events already installed");
    }
    if (&c == &activeContext() && !runtime().isExportClockHooksInstalled() && runtime().isOfflineRenderClockAvailable())
        c.ownsSceneHook = runtime().setExportClockHooksEnabled(true);
    (void)capabilities(c);
    std::lock_guard lock(c.mutex);
    if (c.events) return failure(ErrorCode::Busy, "installEvents", "Events already installed");
    if (!c.fence->owner) {
        c.fence        = std::make_shared<CallbackFence>();
        c.fence->owner = &c;
    }
    c.events = std::move(slot);
    return okStatus();
}
Status uninstallEvents(Context& c) {
    std::shared_ptr<CallbackFence> fence;
    std::shared_ptr<Events>        old;
    decltype(c.tasks)              pending;
    std::function<void(Status)>    observer;
    std::shared_ptr<std::atomic_bool> observerCancel;
    {
        std::lock_guard lock(c.mutex);
        fence = c.fence;
        if (CallbackLease::inside(fence.get())) return failure(ErrorCode::Busy, "uninstallEvents", "Inside callback");
        std::lock_guard gate(fence->mutex);
        fence->owner = nullptr;
        if (fence->active) return failure(ErrorCode::Busy, "uninstallEvents", "Callbacks in flight");
        old.swap(c.events);
        c.seekPending.reset();
        pending.swap(c.tasks);
        observerCancel.swap(c.observerCancel);
        observer = std::move(c.observerDone);
    }
    runtime().cancelObserverServerTeleport(observerCancel);
    for (auto& [id, done] : pending)
        if (done) try {
                done(TaskOutcome::Shutdown);
            } catch (...) {}
    if (observer) try {
            observer(failure(ErrorCode::Cancelled, "setServerObserverFeet", "Shutdown"));
        } catch (...) {}
    return okStatus();
}
Status setPacketCaptureMode(Context& c, PacketCaptureMode mode) {
    auto& rt = runtime();
    if (mode != PacketCaptureMode::Off && !rt.isPacketCaptureReady()) return unavailable("setPacketCaptureMode");
    {
        std::lock_guard lock(c.mutex);
        c.mode = mode;
    }
    rt.setRecordingPacketsActive(mode != PacketCaptureMode::Off);
    return okStatus();
}
Status setSimulationMode(Context& c, SimulationMode const& next) {
    return onGameThread(c, "setSimulationMode", {}, [&](Runtime& rt) -> Status {
        core::replay::SimulationModeTransition plan;
        bool wasGated;
        {
            std::lock_guard lock(c.mutex);
            wasGated = c.simulation.gateClientTicks;
            plan = core::replay::planSimulationModeTransition(
                c.simulation, next, c.claimedGrant, c.consumedGrant, /*allowZeroGrantTick=*/false
            );
        }
        if (plan.decision == core::replay::SimulationModeDecision::Invalid)
            return failure(ErrorCode::InvalidArgument, "setSimulationMode", "Invalid tick grant or scale");
        if (plan.decision == core::replay::SimulationModeDecision::Busy)
            return failure(ErrorCode::Busy, "setSimulationMode", "Tick grant pending");
        if (next.gateClientTicks && !wasGated && !rt.beginOfflineTickGate()) return unavailable("beginOfflineTickGate");
        if (wasGated && !next.gateClientTicks) rt.endOfflineTickGate();
        rt.setReplayIsolation(next.isolated, next.joined, next.suppressServerSubTick);
        rt.setSimTimeScale(next.timeScale);
        if (plan.simPausedChanged || plan.startingSession) rt.setSimPaused(next.paused);
        if (plan.levelPausedChanged || plan.simPausedChanged || plan.startingSession)
            rt.setLevelSimPaused(next.levelPaused);
        std::lock_guard lock(c.mutex);
        c.simulation    = plan.nextMode;
        c.claimedGrant  = plan.nextClaimedGrant;
        c.consumedGrant = plan.nextConsumedGrant;
        if (!next.isolated || !next.joined) c.seekPending.reset();
        return okStatus();
    });
}
Result<Ticket>
postToGameThread(Context& c, WorldGuard g, std::function<void()> task, std::function<void(TaskOutcome)> done) {
    if (!task || !done) return failure(ErrorCode::InvalidArgument, "postToGameThread", "Missing callback");
    if (!runtime().isInitialized() || runtime().isStopping()) return unavailable("postToGameThread");
    Ticket                         id = c.ticket();
    std::shared_ptr<CallbackFence> fence;
    {
        std::lock_guard lock(c.mutex);
        if (!c.fence->owner || c.tasks.size() >= 128)
            return failure(ErrorCode::Busy, "postToGameThread", "Queue closed or full");
        fence = c.fence;
        c.tasks.emplace(id.sequence, std::move(done));
    }
    auto claim = std::shared_ptr<bool>(new bool(false), [fence, id](bool* ran) {
        bool evicted = !*ran;
        delete ran;
        if (!evicted) return;
        CallbackLease lease(fence);
        if (!lease.owner) return;
        std::function<void(TaskOutcome)> finish;
        {
            std::lock_guard lock(lease.owner->mutex);
            auto            node = lease.owner->tasks.extract(id.sequence);
            if (node) finish = std::move(node.mapped());
        }
        if (finish) try {
                finish(TaskOutcome::Evicted);
            } catch (...) {}
    });
    runtime().enqueueGameThreadCallback([fence, id, g, claim, task = std::move(task)] {
        *claim = true;
        CallbackLease lease(fence);
        if (!lease.owner) return;
        auto&                            ctx = *lease.owner;
        std::function<void(TaskOutcome)> finish;
        {
            std::lock_guard lock(ctx.mutex);
            auto            node = ctx.tasks.extract(id.sequence);
            if (!node) return;
            finish = std::move(node.mapped());
        }
        auto outcome = TaskOutcome::Cancelled;
        if (g == currentGuard(ctx)) {
            try {
                task();
                outcome = TaskOutcome::Executed;
            } catch (...) {
                outcome = TaskOutcome::Rejected;
            }
        }
        try {
            finish(outcome);
        } catch (...) {}
    });
    return id;
}
CapabilitySnapshot capabilities(Context& c) {
    auto input        = measureCapabilities(c, mc::RefreshReason::Manual);
    input.revision    = ++c.revision;
    input.gameVersion = system::gameVersion(c);
    auto const report = mc::evaluateAndroidCapabilities(input);
    auto key = report.snapshot.gameVersion + '\0' + report.majorLine + '\0' + report.buildIdHex + '\0'
             + std::to_string(report.availableCount()) + '\0' + std::to_string(report.unavailableCount());
    for (auto const& entry : report.entries) {
        if (!entry.state.available) key += '\0' + entry.primitive + '\0' + entry.state.reason;
    }
    bool changed;
    {
        std::lock_guard lock(c.mutex);
        changed = c.lastCapabilitiesLogKey != key;
        if (changed) c.lastCapabilitiesLogKey = std::move(key);
    }
    if (changed) {
        const auto formatted = mc::formatAndroidStartupReport(report);
        std::size_t pos      = 0;
        while (pos < formatted.size()) {
            const auto next = formatted.find('\n', pos);
            const auto end  = next == std::string::npos ? formatted.size() : next;
            if (end > pos) {
                playback::log::info(c, "{}", std::string_view(formatted).substr(pos, end - pos));
            }
            pos = next == std::string::npos ? formatted.size() : next + 1;
        }
    }
    return report.snapshot;
}
SessionState sessionState(Context& ctx) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    const auto&  rt        = platform::android::AndroidGameRuntime::instance();
    const auto   world     = rt.activeWorldIdentity();
    const auto   identity  = rt.readLocalIdentity();
    const auto   dimension = rt.readDimensionTransitionSnapshot();
    SessionState state;
    state.inWorld        = rt.isInWorld();
    state.inServer       = rt.isInServer();
    state.leaveDone      = rt.isLeaveGameDone();
    state.networkReady   = rt.isPacketReplayReady() && !rt.isStopping();
    const auto sessionId = rt.worldSessionId();
    {
        std::lock_guard lock(ctx.mutex);
        state.guard = {ctx.generation, sessionId, dimension.localDimensionId};
    }
    state.screenName             = rt.currentTopScreen();
    state.screenOpen             = !state.screenName.empty() && state.screenName != "hud_screen";
    state.localViewSampleRate    = rt.localViewSampleRate();
    state.connectionId           = rt.connectionId();
    state.loadingScreenVisible   = dimension.loadingScreenVisible;
    state.waitingForDimensionAck = dimension.waitingForAck;
    state.playerAvailable        = dimension.playerAvailable;
    state.clientAvailable        = dimension.clientAvailable;
    state.readyToRender          = dimension.readyToRender;
    if (!state.guard.sessionId || world.worldSessionId != state.guard.sessionId) return state;
    state.worldName  = world.worldName;
    state.levelId    = world.levelId;
    state.worldReady = state.inWorld && rt.isClientTickReady() && state.readyToRender && state.playerAvailable
                    && state.clientAvailable && !state.loadingScreenVisible && !state.waitingForDimensionAck
                    && state.guard.dimensionId >= 0;
    if (identity.worldSessionId == state.guard.sessionId) {
        state.gameType       = identity.gameType;
        state.localActorId   = identity.uniqueId.value_or(0);
        state.localRuntimeId = identity.runtimeId.value_or(0);
        if (identity.uuid)
            std::copy(identity.uuid->begin(), identity.uuid->end(), state.localPlayerUuid.emplace().begin());
        state.localIdentityTrusted = identity.isValid();
    }
    return state;
#else
    std::lock_guard lock(ctx.mutex);
    return ctx.session;
#endif
}
} // namespace client
} // namespace playback::game

namespace playback::platform::android::mc::detail {
game::LocalPlayerRemapResult remapNativeLocalPlayerPacket(
    game::Context&                    ctx,
    uint16_t                          packetId,
    std::string_view                  payload,
    game::LocalPlayerRemapSpec const& spec,
    std::optional<uint32_t>           serializationMode
);
} // namespace playback::platform::android::mc::detail

namespace playback::game::client {
LocalPlayerRemapResult remapLocalPlayerPacket(
    Context&                    ctx,
    std::uint16_t               packetId,
    std::string_view            payload,
    LocalPlayerRemapSpec const& spec,
    std::optional<std::uint32_t> serializationMode
) {
    return platform::android::mc::detail::remapNativeLocalPlayerPacket(ctx, packetId, payload, spec, serializationMode);
}
} // namespace playback::game::client

namespace playback::platform::android::mc {
template <class F, class T>
static bool deliver(game::Context& c, F game::Events::* member, T const& value) {
    std::shared_ptr<game::Events>        events;
    std::shared_ptr<game::CallbackFence> fence;
    {
        std::lock_guard lock(c.mutex);
        events = c.events;
        fence  = c.fence;
    }
    game::CallbackLease lease(fence);
    if (!lease.owner || !events || !((*events).*member)) return false;
    try {
        ((*events).*member)(value);
        return true;
    } catch (...) {
        return false;
    }
}
bool dispatchClientTick(game::Context& c, game::TickSample const& sample) {
    auto tick = sample;
    {
        std::lock_guard lock(c.mutex);
        if (c.simulation.gateClientTicks && !c.claimedGrant) return false;
        tick.offlineTick = c.claimedGrant;
    }
    return deliver(c, &game::Events::tick, tick);
}
void dispatchClientUpdate(game::Context& c, game::ClientUpdateSample const& sample) {
    (void)game::audio::drainReceipts(c);
    deliver(c, &game::Events::update, sample);
}
void dispatchPacket(game::Context& c, game::PacketView const& packet) {
    namespace ids = core::protocol::PacketIds;
    constexpr uint16_t playerHotbar = 48, inventoryContent = 49, inventorySlot = 50;
    std::optional<int32_t> target;
    {
        std::lock_guard lock(c.mutex);
        if (c.mode == game::PacketCaptureMode::Off) return;
        if (c.mode == game::PacketCaptureMode::ReplayRequests
            && (packet.direction != game::PacketDirection::Outbound
                || packet.packetId != core::protocol::PacketIds::SubChunkRequestPacket))
            return;
        if (!packet.synthetic && packet.direction == game::PacketDirection::Inbound
            && packet.guard.generation == c.generation && packet.guard.sessionId == game::runtime().worldSessionId()) {
            auto& state = c.observed;
            if (state.session != packet.guard.sessionId || packet.packetId == ids::StartGame) {
                state = {};
                state.session = packet.guard.sessionId;
            }
            auto bytes = packet.payload;
            switch (packet.packetId) {
            case ids::StartGame: {
                core::protocol::StartGameEnvironmentValues env;
                if (core::protocol::parseStartGameEnvironment(bytes, env)) {
                    state.daylightCycle = env.gameRuleDoDaylightCycle && !env.daylightLocked;
                    state.weatherCycle = env.gameRuleDoWeatherCycle;
                }
                break;
            }
            case ids::SetTime:
                if (auto t = core::protocol::parseSetTime(bytes)) state.time = t->time;
                break;
            case ids::GameRulesChanged:
                if (auto rules = core::protocol::parseGameRulesChanged(bytes)) {
                    for (auto const& rule : rules->rules) {
                        if (rule.type != core::protocol::GameRuleType::Bool) continue;
                        if (rule.name == "dodaylightcycle" || rule.name == "doDaylightCycle") state.daylightCycle = rule.boolValue;
                        if (rule.name == "doweathercycle" || rule.name == "doWeatherCycle") state.weatherCycle = rule.boolValue;
                    }
                }
                break;
            case ids::DimensionDataPacket: {
                std::vector<game::DimensionProfile> profiles;
                if (core::protocol::parseDimensionDataPacket(bytes, profiles)) state.definitions.emplace(bytes);
                break;
            }
            case ids::ChangeDimension:
                if (auto change = core::protocol::parseChangeDimension(bytes); change && change->dimensionId >= 0)
                    target = change->dimensionId;
                break;
            case playerHotbar:
                if (!bytes.empty() && bytes.size() <= 16) state.hotbar = game::Packet{playerHotbar, std::string(bytes)};
                break;
            case inventoryContent:
            case inventorySlot: {
                // Keep the native full-container image followed by the last update per slot.
                // Other container IDs describe transient screens, not the player's inventory.
                auto container = core::protocol::readVarUInt(bytes);
                if (!container || (*container != 0 && *container != 119 && *container != 120)) break;
                uint32_t base = static_cast<uint32_t>(*container) << 8;
                uint32_t key = base;
                if (packet.packetId == inventoryContent) {
                    if (bytes.empty() || bytes.size() > 4 * 1024 * 1024) break;
                    state.inventory.erase(state.inventory.lower_bound(base), state.inventory.lower_bound(base + 256));
                } else {
                    auto slot = core::protocol::readVarUInt(bytes);
                    if (!slot || *slot >= (*container == 0 ? 36u : *container == 119 ? 1u : 4u)
                        || bytes.empty() || bytes.size() > 256 * 1024) break;
                    key += 1 + static_cast<uint32_t>(*slot);
                }
                state.inventory[key] = {static_cast<uint16_t>(packet.packetId), std::string(packet.payload)};
                break;
            }
            case ids::PlayerEquipment:
            case ids::MobArmorEquipment:
            case ids::UpdateAttributes: {
                auto actor = core::protocol::readVarUInt(bytes);
                if (!actor || !*actor || bytes.empty() || bytes.size() > 256 * 1024) break;
                auto id = static_cast<uint16_t>(packet.packetId);
                auto key = std::pair{id, *actor};
                if (id == ids::PlayerEquipment) {
                    // Item descriptor followed by inventory slot, hotbar slot and container ID.
                    if (bytes.size() < 4) break;
                    auto const containerId = static_cast<uint8_t>(bytes.back());
                    if (containerId == 119) key.first |= 0x8000u; // Offhand cache key only; preserve the wire ID.
                    else if (containerId != 0) break;
                }
                if (state.equipment.size() < 256 || state.equipment.contains(key))
                    state.equipment[key] = {id, std::string(packet.payload)};
                break;
            }
            }
        }
    }
    if (target) dispatchDimensionTransitionPending(c, *target);
    deliver(c, &game::Events::packet, packet);
}
void dispatchSessionChanged(game::Context& c, game::SessionState const& state) {
    if (state.guard != game::currentGuard(c)) return;
    if (c.presentationGuard && *c.presentationGuard != state.guard)
        game::restorePresentation(c, /*dimensionChangeOnly=*/true);
    decltype(c.leases)                expired;
    std::function<void(game::Status)> cancelled;
    std::shared_ptr<std::atomic_bool> observerCancel;
    {
        std::lock_guard lock(c.mutex);
        if (c.session.guard != state.guard) {
            expired.swap(c.leases);
            observerCancel.swap(c.observerCancel);
            cancelled = std::move(c.observerDone);
        }
        c.session = state;
    }
    game::runtime().cancelObserverServerTeleport(observerCancel);
    if (cancelled) try {
            cancelled(game::failure(game::ErrorCode::StaleSession, "setServerObserverFeet", "World changed"));
        } catch (...) {}
    deliver(c, &game::Events::capabilitiesChanged, game::client::capabilities(c));
    deliver(c, &game::Events::sessionChanged, state);
}
void dispatchMemorySound(game::Context& c, game::MemorySoundEvent const& event) {
    deliver(c, &game::Events::memorySound, event);
}
void dispatchDimensionTransitionPending(game::Context& c, int32_t id) {
    deliver(c, &game::Events::dimensionPending, id);
}
void dispatchLocalViewFrame(game::Context& c, float dt) { deliver(c, &game::Events::localViewSample, dt); }
} // namespace playback::platform::android::mc
