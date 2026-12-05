#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/core/util/PathUtf8.h"
#include "playback/ports/PlatformHost.h"

#if defined(__ANDROID__)
#include <dlfcn.h>
#endif

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <thread>
#include <utility>

namespace playback::platform::android {

namespace {

using CiUpdateFn                 = bool (*)(void* ci, bool a, bool b);
using CiBoolFn                   = bool (*)(void* ci);
using CiVoidFn                   = void (*)(void* ci);
using CiPtrFn                    = void* (*)(void* ci);
using CiGetLocalPlayerFn         = void* (*)(void* ci);
using MgBoolFn                   = bool (*)(void* mg);
using MgPtrFn                    = void* (*)(void* mg);
using MscTickFn                  = uint32_t (*)(void* controller);
using LevelTickFn                = void (*)(void* level);
using LoopbackSendFn             = void (*)(void* sender, void* packet);
using OptionsSetViewPerspFn      = void (*)(void* options, int perspective);
using McSetSimTimePauseFn        = void (*)(void* mc, bool paused);
using McSetSimTimeScaleFn        = void (*)(void* mc, float scale);
using DeleteVoidFn               = void (*)(void* ptr);

constexpr size_t kMaxQueuedGameTasks = 128;
constexpr float  kMinSimTimeScale    = 0.05f;
constexpr float  kMaxSimTimeScale    = 8.0f;
constexpr float  kMinPitchDegrees    = -89.9f;
constexpr float  kMaxPitchDegrees    = 89.9f;

struct Vec3Data {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
};

struct StateVectorData {
    Vec3Data pos{};
    Vec3Data posPrev{};
    Vec3Data posDelta{};
};
static_assert(sizeof(StateVectorData) == 36, "StateVectorData size mismatch");

struct ActorRotationData {
    float pitch{0.0f};
    float yaw{0.0f};
    float prevPitch{0.0f};
    float prevYaw{0.0f};
};
static_assert(sizeof(ActorRotationData) == 16, "ActorRotationData size mismatch");

// Matches Android NDK libc++ std::string (24 bytes, non-trivial dtor for AAPCS64 x8 sret).
struct alignas(8) McLibcxxString {
    uint64_t words[3]{0, 0, 0};

    McLibcxxString() noexcept = default;
    McLibcxxString(McLibcxxString const&) = delete;
    McLibcxxString& operator=(McLibcxxString const&) = delete;
    ~McLibcxxString() noexcept {}
};
static_assert(sizeof(McLibcxxString) == 24, "McLibcxxString must match libc++ std::string size");

using SceneStackGetTopScreenNameFn = McLibcxxString (*)(void* sceneStack);

struct DetourDepthGuard {
    std::atomic<int>& depth;
    explicit DetourDepthGuard(std::atomic<int>& d) noexcept : depth(d) {
        depth.fetch_add(1, std::memory_order_acq_rel);
    }
    ~DetourDepthGuard() { depth.fetch_sub(1, std::memory_order_acq_rel); }

    DetourDepthGuard(DetourDepthGuard const&)            = delete;
    DetourDepthGuard& operator=(DetourDepthGuard const&) = delete;
};

[[nodiscard]] inline uintptr_t stripTag(uintptr_t p) noexcept {
    return p & 0x00FFFFFFFFFFFFFFULL;
}

[[nodiscard]] inline bool isSaneAddr(uintptr_t p) noexcept {
    return stripTag(p) >= 0x10000ULL;
}

[[nodiscard]] inline bool isSanePtr(void const* p) noexcept {
    return isSaneAddr(reinterpret_cast<uintptr_t>(p));
}

[[nodiscard]] inline bool isCodePtrInImage(uintptr_t va, AndroidGameAnchors const& anchors) noexcept {
    uintptr_t const clean = stripTag(va);
    if (clean < 0x10000ULL) return false;
    if (anchors.textStart != 0 && anchors.textEnd > anchors.textStart) {
        return clean >= stripTag(anchors.textStart) && clean < stripTag(anchors.textEnd);
    }
    return true;
}

template <typename T>
[[nodiscard]] inline T readField(void const* base, int32_t offset) noexcept {
    T val{};
    std::memcpy(&val, static_cast<uint8_t const*>(base) + offset, sizeof(T));
    return val;
}

template <typename T>
inline void writeField(void* base, int32_t offset, T const& val) noexcept {
    std::memcpy(static_cast<uint8_t*>(base) + offset, &val, sizeof(T));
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
    uintptr_t const  fnStart          = stripTag(anchors.ciIsInGameVa);
    uintptr_t const  textEnd          = stripTag(anchors.textEnd);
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
                        uintptr_t const vt = stripTag(anchors.vtableClientInstance);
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
    uintptr_t const  fnStart         = stripTag(getSsVa);
    uintptr_t const  textEnd         = stripTag(anchors.textEnd);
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

[[nodiscard]] void* getMinecraftGamePtr(void* ci, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(ci)) {
        return nullptr;
    }
    void* mg = nullptr;
    if (a.ciMinecraftGameOff >= 0) {
        mg = readField<void*>(ci, a.ciMinecraftGameOff);
    }
    if (!isSanePtr(mg) && isCodePtrInImage(a.ciGetMinecraftGameVa, a)) {
        mg = reinterpret_cast<CiPtrFn>(stripTag(a.ciGetMinecraftGameVa))(ci);
    }
    return isSanePtr(mg) ? mg : nullptr;
}

[[nodiscard]] void* getLevelListCachePtr(void* mg, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(mg)) {
        return nullptr;
    }
    void* llc = nullptr;
    if (isCodePtrInImage(a.mgGetLevelListCacheVa, a)) {
        llc = reinterpret_cast<MgPtrFn>(stripTag(a.mgGetLevelListCacheVa))(mg);
    }
    if (!isSanePtr(llc) && a.mgLevelListCacheOff >= 0) {
        llc = readField<void*>(mg, a.mgLevelListCacheOff);
    }
    return isSanePtr(llc) ? llc : nullptr;
}

[[nodiscard]] bool isAnyServerActive(void* mg, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(mg)) {
        return false;
    }
    if (isCodePtrInImage(a.mgIsInServerVa, a)
        && reinterpret_cast<MgBoolFn>(stripTag(a.mgIsInServerVa))(mg)) {
        return true;
    }
    if (isCodePtrInImage(a.mgGetServerInstanceVa, a)
        && isSanePtr(reinterpret_cast<MgPtrFn>(stripTag(a.mgGetServerInstanceVa))(mg))) {
        return true;
    }
    if (a.mgGameServerStartupOff >= 0) {
        void* igss = reinterpret_cast<uint8_t*>(mg) + a.mgGameServerStartupOff;
        if (isCodePtrInImage(a.igssIsInServerVa, a)
            && reinterpret_cast<MgBoolFn>(stripTag(a.igssIsInServerVa))(igss)) {
            return true;
        }
        if (isCodePtrInImage(a.igssCanStartLocalServerVa, a)
            && !reinterpret_cast<MgBoolFn>(stripTag(a.igssCanStartLocalServerVa))(igss)) {
            return true;
        }
    }
    return false;
}

bool clientInstanceUpdateDetour(void* ci, bool a, bool b) {
    return AndroidGameRuntime::instance().onClientInstanceUpdate(ci, a, b);
}

void levelTickDetour(void* level) {
    AndroidGameRuntime::instance().onLevelTick(level);
}

void loopbackSendDetour(void* sender, void* packet) {
    AndroidGameRuntime::instance().onLoopbackSend(sender, packet);
}

uint32_t minecraftScreenControllerTickDetour(void* controller) {
    return AndroidGameRuntime::instance().onMinecraftScreenControllerTick(controller);
}

} // namespace

struct AndroidGameRuntime::HookOwner {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    pl::memory::HookHandle updateHook;
    pl::memory::HookHandle levelTickHook;
    pl::memory::HookHandle packetHook;
    pl::memory::HookHandle mscTickHook;
#endif
};

AndroidGameRuntime& AndroidGameRuntime::instance() {
    static AndroidGameRuntime runtime;
    return runtime;
}

AndroidGameRuntime::AndroidGameRuntime() : mHookOwner(std::make_unique<HookOwner>()) {}

AndroidGameRuntime::~AndroidGameRuntime() { shutdown(); }

bool AndroidGameRuntime::initialize() {
    std::lock_guard lock(mLifecycleMutex);
    if (mInitialized) {
        return mAnchors.mcpeFound && mUpdateHooked.load(std::memory_order_acquire);
    }

    mStopping.store(false, std::memory_order_release);
    mAnchors       = resolveAndroidGameAnchors();
    mDetourAnchors = mAnchors;
    mInitialized   = true;

    if (!mAnchors.mcpeFound) {
        ports::logWarn("AndroidGameRuntime: libminecraftpe.so not loaded; runtime hooks disabled");
        return false;
    }

    mMcDeleteFn.store(resolveMinecraftDeleteFn(), std::memory_order_release);
    mCiSceneStackOff = resolveCiSceneStackOff(mDetourAnchors);

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (isCodePtrInImage(mDetourAnchors.ciUpdateVa, mDetourAnchors)) {
        pl::memory::FuncPtr    orig = nullptr;
        pl::memory::HookHandle handle(
            reinterpret_cast<pl::memory::FuncPtr>(stripTag(mDetourAnchors.ciUpdateVa)),
            reinterpret_cast<pl::memory::FuncPtr>(&clientInstanceUpdateDetour),
            &orig,
            pl::memory::HookPriority::Normal
        );
        if (handle.installed() && orig != nullptr) {
            mOrigUpdate.store(orig, std::memory_order_release);
            mHookOwner->updateHook = std::move(handle);
            mUpdateHooked.store(true, std::memory_order_release);
        } else {
            ports::logWarn("AndroidGameRuntime: failed to hook ClientInstance::update");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: ClientInstance::update anchor unresolved; update hook skipped");
    }

    if (isCodePtrInImage(mDetourAnchors.levelTickVa, mDetourAnchors)) {
        pl::memory::FuncPtr    orig = nullptr;
        pl::memory::HookHandle handle(
            reinterpret_cast<pl::memory::FuncPtr>(stripTag(mDetourAnchors.levelTickVa)),
            reinterpret_cast<pl::memory::FuncPtr>(&levelTickDetour),
            &orig,
            pl::memory::HookPriority::Normal
        );
        if (handle.installed() && orig != nullptr) {
            mOrigLevelTick.store(orig, std::memory_order_release);
            mHookOwner->levelTickHook = std::move(handle);
            mLevelTickHooked.store(true, std::memory_order_release);
        } else {
            ports::logWarn("AndroidGameRuntime: failed to hook Level::tick");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: Level::tick anchor unresolved; tick hook skipped");
    }

    if (isCodePtrInImage(mDetourAnchors.loopbackSendVa, mDetourAnchors)) {
        pl::memory::FuncPtr    orig = nullptr;
        pl::memory::HookHandle handle(
            reinterpret_cast<pl::memory::FuncPtr>(stripTag(mDetourAnchors.loopbackSendVa)),
            reinterpret_cast<pl::memory::FuncPtr>(&loopbackSendDetour),
            &orig,
            pl::memory::HookPriority::Normal
        );
        if (handle.installed() && orig != nullptr) {
            mOrigLoopbackSend.store(orig, std::memory_order_release);
            mHookOwner->packetHook = std::move(handle);
            mPacketHooked.store(true, std::memory_order_release);
        } else {
            ports::logWarn("AndroidGameRuntime: failed to hook LoopbackPacketSender::send");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: LoopbackPacketSender::send anchor unresolved; packet hook skipped");
    }

    if (isCodePtrInImage(mDetourAnchors.mscTickVa, mDetourAnchors) && mDetourAnchors.mscScreenModelOff >= 0) {
        pl::memory::FuncPtr    orig = nullptr;
        pl::memory::HookHandle handle(
            reinterpret_cast<pl::memory::FuncPtr>(stripTag(mDetourAnchors.mscTickVa)),
            reinterpret_cast<pl::memory::FuncPtr>(&minecraftScreenControllerTickDetour),
            &orig,
            pl::memory::HookPriority::Normal
        );
        if (handle.installed() && orig != nullptr) {
            mOrigMscTick.store(orig, std::memory_order_release);
            mHookOwner->mscTickHook = std::move(handle);
            mMscTickHooked.store(true, std::memory_order_release);
        } else {
            ports::logWarn("AndroidGameRuntime: failed to hook MinecraftScreenController::tick");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: MinecraftScreenController::tick anchor unresolved; mscTick hook skipped");
    }

    mHasWorldLaunchHooks.store(mAnchors.hasWorldLaunchHooks(), std::memory_order_release);
#else
    ports::logWarn("AndroidGameRuntime: preloader hook backend unavailable in this build");
#endif

    return mUpdateHooked.load(std::memory_order_acquire);
}

void AndroidGameRuntime::shutdown() {
    mStopping.store(true, std::memory_order_release);
    clearCameraOverride();

    {
        std::lock_guard lock(mLifecycleMutex);
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) {
            mHookOwner->mscTickHook.reset();
            mHookOwner->packetHook.reset();
            mHookOwner->levelTickHook.reset();
            mHookOwner->updateHook.reset();
        }
#endif
        mUpdateHooked.store(false, std::memory_order_release);
        mLevelTickHooked.store(false, std::memory_order_release);
        mPacketHooked.store(false, std::memory_order_release);
        mMscTickHooked.store(false, std::memory_order_release);
        mHasWorldLaunchHooks.store(false, std::memory_order_release);
    }

    // Drain active detours after unhooking and before clearing anchors or callbacks.
    waitForActiveDetours();

    {
        std::queue<std::function<void(void* ci)>> discarded;
        std::lock_guard                           tlock(mTaskMutex);
        discarded.swap(mGameTasks);
    }

    {
        std::lock_guard clock(mTickCallbackMutex);
        mTickCallback = {};
    }

    {
        std::lock_guard lock(mLifecycleMutex);
        if (mStopping.load(std::memory_order_acquire)) {
            mOrigUpdate.store(nullptr, std::memory_order_release);
            mOrigLevelTick.store(nullptr, std::memory_order_release);
            mOrigLoopbackSend.store(nullptr, std::memory_order_release);
            mOrigMscTick.store(nullptr, std::memory_order_release);
            mMcDeleteFn.store(nullptr, std::memory_order_release);
            mInWorld.store(false, std::memory_order_release);
            mInServer.store(false, std::memory_order_release);
            mIsLeaveGameDone.store(true, std::memory_order_release);
            mWorldsPathCaptured.store(false, std::memory_order_release);
            mClientInstance.store(nullptr, std::memory_order_release);
            mScreenModel.store(nullptr, std::memory_order_release);
            mPacketsSinceTick.store(0u, std::memory_order_release);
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
        std::lock_guard slock(mScreenMutex);
        mTopScreen.clear();
    }
    {
        std::lock_guard wlock(mWorldsPathMutex);
        mWorldsBasePath.clear();
    }
}

void AndroidGameRuntime::waitForActiveDetours(int timeoutMs) const noexcept {
    auto const clampedMs = timeoutMs > 0 ? timeoutMs : 0;
    auto const deadline  = std::chrono::steady_clock::now() + std::chrono::milliseconds(clampedMs);
    while (mActiveDetours.load(std::memory_order_acquire) > 0) {
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void AndroidGameRuntime::setTickCallback(TickCallback cb) {
    std::lock_guard lock(mTickCallbackMutex);
    mTickCallback = std::move(cb);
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
    out.updateHooked     = mUpdateHooked.load(std::memory_order_acquire);
    out.levelTickHooked  = mLevelTickHooked.load(std::memory_order_acquire);
    out.packetHooked     = mPacketHooked.load(std::memory_order_acquire);
    out.mscTickHooked    = mMscTickHooked.load(std::memory_order_acquire);
    out.hasClient        = isSanePtr(mClientInstance.load(std::memory_order_acquire));
    out.hasScreenModel   = isSanePtr(mScreenModel.load(std::memory_order_acquire));
    out.worldLaunchReady = canLaunchReplayWorld();
    out.inWorld          = mInWorld.load(std::memory_order_acquire);
    out.topScreen        = currentTopScreen();
    out.updateTicks      = mUpdateTicks.load(std::memory_order_relaxed);
    out.levelTicks       = mLevelTicks.load(std::memory_order_relaxed);
    out.observedPackets  = mObservedPackets.load(std::memory_order_relaxed);
    return out;
}

AndroidGameAnchors const& AndroidGameRuntime::anchors() const noexcept { return mAnchors; }

bool AndroidGameRuntime::isInWorld() const noexcept { return mInWorld.load(std::memory_order_acquire); }

bool AndroidGameRuntime::canLaunchReplayWorld() const noexcept {
    return mHasWorldLaunchHooks.load(std::memory_order_acquire)
        && isSanePtr(mClientInstance.load(std::memory_order_acquire))
        && isSanePtr(mScreenModel.load(std::memory_order_acquire));
}

bool AndroidGameRuntime::isInServer() const noexcept { return mInServer.load(std::memory_order_acquire); }

bool AndroidGameRuntime::isLeaveGameDone() const noexcept {
    return mIsLeaveGameDone.load(std::memory_order_acquire);
}

std::filesystem::path AndroidGameRuntime::worldsRootPath() const {
    {
        std::lock_guard lock(mWorldsPathMutex);
        if (!mWorldsBasePath.empty()) {
            return mWorldsBasePath;
        }
    }
    if (auto* host = ports::tryPlatformHost()) {
        std::error_code ec;
        auto const      base           = host->modDir().parent_path().parent_path();
        auto const      internalMojang = base / "internal" / "games" / "com.mojang";
        if (std::filesystem::exists(internalMojang, ec)) {
            return internalMojang / "minecraftWorlds";
        }
        auto const directMojang = base / "games" / "com.mojang";
        if (std::filesystem::exists(directMojang, ec)) {
            return directMojang / "minecraftWorlds";
        }
    }
    return "/storage/emulated/0/Android/data/com.mojang.minecraftpe/files/games/com.mojang/minecraftWorlds";
}

void AndroidGameRuntime::launchReplayWorldAsync(
    std::string                                     levelId,
    std::string                                     levelName,
    std::function<void(bool ok, std::string error)> onResult
) {
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)) {
        if (onResult) {
            onResult(false, "Runtime update hook unavailable");
        }
        return;
    }

    enqueueGameTask([this, levelId = std::move(levelId), levelName = std::move(levelName), onResult = std::move(onResult)](
                        void* ci
                    ) mutable {
        auto finish = [&](bool ok, std::string error) {
            if (onResult) {
                onResult(ok, std::move(error));
            }
        };

        if (!isSanePtr(ci)) {
            finish(false, "ClientInstance unavailable");
            return;
        }

        AndroidGameAnchors const& a = mDetourAnchors;

        bool inGameNow = mInWorld.load(std::memory_order_acquire);
        if (isCodePtrInImage(a.ciIsInGameVa, a)) {
            inGameNow = reinterpret_cast<CiBoolFn>(stripTag(a.ciIsInGameVa))(ci);
        }
        void* mg = getMinecraftGamePtr(ci, a);
        bool inServerNow = mInServer.load(std::memory_order_acquire);
        if (isSanePtr(mg)) {
            inServerNow = isAnyServerActive(mg, a);
        }
        if (inGameNow || inServerNow) {
            finish(false, "Cannot launch while in world/server");
            return;
        }

        void* msm = mScreenModel.load(std::memory_order_acquire);
        if (!isSanePtr(msm) || !isCodePtrInImage(a.msmStartLocalServerAsyncVa, a)
            || !isCodePtrInImage(a.levelSettingsDefaultCtorVa, a) || !isCodePtrInImage(a.levelSettingsDtorVa, a)) {
            finish(false, "World launch anchors or ScreenModel unavailable");
            return;
        }

        void* llc = getLevelListCachePtr(mg, a);
        if (isSanePtr(llc) && a.llcRefreshLevelSlot >= 0) {
            uintptr_t const llcVt = readField<uintptr_t>(llc, 0);
            if (isSaneAddr(llcVt)) {
                uintptr_t const refreshFn =
                    readField<uintptr_t>(reinterpret_cast<void const*>(stripTag(llcVt)), a.llcRefreshLevelSlot * 8);
                if (isCodePtrInImage(refreshFn, a)) {
                    using LlcStrFn = void (*)(void* llc, std::string const&);
                    reinterpret_cast<LlcStrFn>(stripTag(refreshFn))(llc, levelId);
                }
            }
        }

        std::string sanitizedName;
        sanitizedName.reserve(22);
        for (unsigned char ch : levelName) {
            if (ch >= 0x20u && ch <= 0x7Eu) {
                sanitizedName.push_back(static_cast<char>(ch));
                if (sanitizedName.size() >= 22u) {
                    break;
                }
            }
        }
        while (!sanitizedName.empty() && sanitizedName.back() == ' ') {
            sanitizedName.pop_back();
        }
        if (sanitizedName.empty()) {
            sanitizedName = "Playback Replay";
        }

        McLibcxxString levelNameStr{};
        {
            auto* bytes = reinterpret_cast<uint8_t*>(&levelNameStr);
            bytes[0] = static_cast<uint8_t>(sanitizedName.size() << 1u);
            std::memcpy(bytes + 1, sanitizedName.data(), sanitizedName.size());
            bytes[1u + sanitizedName.size()] = '\0';
        }

        alignas(16) uint8_t settingsBuf[0x800]{};
        using CtorDtorFn = void (*)(void*);
        reinterpret_cast<CtorDtorFn>(stripTag(a.levelSettingsDefaultCtorVa))(settingsBuf);

        using MsmStartLocalServerFn =
            void (*)(void* msm, std::string const* levelId, McLibcxxString* levelNameInOut, void const* levelSettings);
        reinterpret_cast<MsmStartLocalServerFn>(stripTag(a.msmStartLocalServerAsyncVa))(
            msm,
            &levelId,
            &levelNameStr,
            settingsBuf
        );

        auto const* outBytes = reinterpret_cast<uint8_t const*>(&levelNameStr);
        if ((outBytes[0] & 1u) != 0u && isSaneAddr(levelNameStr.words[2])) {
            void* delFn = mMcDeleteFn.load(std::memory_order_acquire);
            if (delFn != nullptr) {
                reinterpret_cast<DeleteVoidFn>(delFn)(reinterpret_cast<void*>(levelNameStr.words[2]));
            }
        }
        levelNameStr.words[0] = 0;
        levelNameStr.words[1] = 0;
        levelNameStr.words[2] = 0;

        reinterpret_cast<CtorDtorFn>(stripTag(a.levelSettingsDtorVa))(settingsBuf);

        if (auto* host = ports::tryPlatformHost()) {
            host->log(
                ports::LogLevel::Info,
                "AndroidGameRuntime: launched replay world id=" + levelId + " name=" + sanitizedName
            );
        }
        finish(true, {});
    });
}

void AndroidGameRuntime::requestLeaveGameAsync() {
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)) {
        return;
    }
    if (isCodePtrInImage(mDetourAnchors.ciRequestLeaveGameAsyncVa, mDetourAnchors)) {
        mIsLeaveGameDone.store(false, std::memory_order_release);
    }
    enqueueGameTask([this](void* ci) {
        if (!isSanePtr(ci)) return;
        AndroidGameAnchors const& a = mDetourAnchors;
        if (!isCodePtrInImage(a.ciRequestLeaveGameAsyncVa, a)) return;
        reinterpret_cast<CiVoidFn>(stripTag(a.ciRequestLeaveGameAsyncVa))(ci);
    });
}

void AndroidGameRuntime::deleteWorldAsync(
    std::string                  levelId,
    std::filesystem::path        worldsRoot,
    std::function<void(bool ok)> onDone
) {
    auto removeDirSafe = [](std::string const& id, std::filesystem::path const& root) -> bool {
        if (id.empty() || id == "." || id == ".." || id.find('/') != std::string::npos
            || id.find('\\') != std::string::npos || root.empty()) {
            return false;
        }
        std::error_code ec;
        std::filesystem::remove_all(root / core::util::utf8ToPath(id), ec);
        return !ec;
    };

    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)) {
        bool const ok = removeDirSafe(levelId, worldsRoot);
        if (onDone) {
            onDone(ok);
        }
        return;
    }

    enqueueGameTask([this, levelId = std::move(levelId), worldsRoot = std::move(worldsRoot), onDone = std::move(onDone),
                     removeDirSafe](void* ci) {
        AndroidGameAnchors const& a = mDetourAnchors;
        if (isSanePtr(ci)) {
            void* mg = getMinecraftGamePtr(ci, a);
            if (isSanePtr(mg) && isAnyServerActive(mg, a)) {
                if (auto* host = ports::tryPlatformHost()) {
                    host->log(
                        ports::LogLevel::Warn,
                        "AndroidGameRuntime: skipped deleting replay world while server active id=" + levelId
                    );
                }
                if (onDone) {
                    onDone(false);
                }
                return;
            }
            void* llc = getLevelListCachePtr(mg, a);
            if (isSanePtr(llc) && a.llcDeleteLevelSlot >= 0) {
                uintptr_t const llcVt = readField<uintptr_t>(llc, 0);
                if (isSaneAddr(llcVt)) {
                    uintptr_t const delFn =
                        readField<uintptr_t>(reinterpret_cast<void const*>(stripTag(llcVt)), a.llcDeleteLevelSlot * 8);
                    if (isCodePtrInImage(delFn, a)) {
                        using LlcDeleteFn = void (*)(void*, std::string const*);
                        reinterpret_cast<LlcDeleteFn>(stripTag(delFn))(llc, &levelId);
                    }
                }
            }
        }
        bool const ok = removeDirSafe(levelId, worldsRoot);
        if (auto* host = ports::tryPlatformHost()) {
            host->log(
                ports::LogLevel::Info,
                "AndroidGameRuntime: deleted replay world id=" + levelId + (ok ? " ok=true" : " ok=false")
            );
        }
        if (onDone) {
            onDone(ok);
        }
    });
}

AndroidLivePose AndroidGameRuntime::readLivePose() const noexcept {
    std::lock_guard lock(mPoseMutex);
    return mLivePose;
}

std::string AndroidGameRuntime::currentTopScreen() const {
    std::lock_guard lock(mScreenMutex);
    return mTopScreen;
}

std::string AndroidGameRuntime::currentMajorLine() const {
    std::lock_guard lock(mLifecycleMutex);
    return mAnchors.majorLine;
}

void AndroidGameRuntime::setCameraOverride(
    bool  active,
    float x,
    float y,
    float z,
    float yaw,
    float pitch,
    float fov
) {
    if (!active) {
        clearCameraOverride();
        return;
    }
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(yaw)
        || !std::isfinite(pitch)) {
        return;
    }
    float const clampedPitch = std::clamp(pitch, kMinPitchDegrees, kMaxPitchDegrees);
    float const safeFov      = (std::isfinite(fov) && fov > 1.0f) ? fov : 70.0f;

    {
        std::lock_guard lock(mOverrideMutex);
        mCameraOverride.active = true;
        mCameraOverride.x      = x;
        mCameraOverride.y      = y;
        mCameraOverride.z      = z;
        mCameraOverride.yaw    = yaw;
        mCameraOverride.pitch  = clampedPitch;
        mCameraOverride.fov    = safeFov;
    }
    mCameraOverrideActive.store(true, std::memory_order_release);
}

void AndroidGameRuntime::clearCameraOverride() {
    mCameraOverrideActive.store(false, std::memory_order_release);
    std::lock_guard lock(mOverrideMutex);
    mCameraOverride.active = false;
}

void AndroidGameRuntime::setThirdPerson(bool thirdPerson) {
    int const perspective = thirdPerson ? 1 : 0;
    enqueueGameTask([this, perspective](void* ci) {
        if (!isSanePtr(ci)) return;
        AndroidGameAnchors const& a = mDetourAnchors;

        void* options = nullptr;
        if (a.ciOptionsOff >= 0) {
            options = readField<void*>(ci, a.ciOptionsOff);
        }
        if (!isSanePtr(options)) return;

        uintptr_t targetFn = 0;
        if (a.optionsSetPlayerViewPerspectiveSlot >= 0) {
            uintptr_t const vt = readField<uintptr_t>(options, 0);
            if (isSaneAddr(vt)) {
                uintptr_t const slotFn = readField<uintptr_t>(
                    reinterpret_cast<void const*>(stripTag(vt)),
                    a.optionsSetPlayerViewPerspectiveSlot * 8
                );
                if (isCodePtrInImage(slotFn, a)) {
                    targetFn = slotFn;
                }
            }
        }
        if (targetFn == 0 && isCodePtrInImage(a.optionsSetPlayerViewPerspectiveVa, a)) {
            targetFn = a.optionsSetPlayerViewPerspectiveVa;
        }
        if (targetFn != 0) {
            reinterpret_cast<OptionsSetViewPerspFn>(stripTag(targetFn))(options, perspective);
        }
    });
}

void AndroidGameRuntime::setSimPaused(bool paused) {
    enqueueGameTask([this, paused](void* ci) {
        if (!isSanePtr(ci)) return;
        AndroidGameAnchors const& a = mDetourAnchors;
        if (a.ciMinecraftOff < 0 || !isCodePtrInImage(a.mcSetSimTimePauseVa, a)) return;

        void* mc = readField<void*>(ci, a.ciMinecraftOff);
        if (!isSanePtr(mc)) return;

        reinterpret_cast<McSetSimTimePauseFn>(stripTag(a.mcSetSimTimePauseVa))(mc, paused);
    });
}

void AndroidGameRuntime::setSimTimeScale(float scale) {
    float const clamped = std::isfinite(scale) ? std::clamp(scale, kMinSimTimeScale, kMaxSimTimeScale) : 1.0f;
    enqueueGameTask([this, clamped](void* ci) {
        if (!isSanePtr(ci)) return;
        AndroidGameAnchors const& a = mDetourAnchors;
        if (a.ciMinecraftOff < 0 || !isCodePtrInImage(a.mcSetSimTimeScaleVa, a)) return;

        void* mc = readField<void*>(ci, a.ciMinecraftOff);
        if (!isSanePtr(mc)) return;

        reinterpret_cast<McSetSimTimeScaleFn>(stripTag(a.mcSetSimTimeScaleVa))(mc, clamped);
    });
}

std::vector<state::ViewportEntityView> AndroidGameRuntime::queryWorldEntities() const {
    if (!isInWorld()) {
        return {};
    }
    AndroidLivePose const pose = readLivePose();
    if (!pose.valid) {
        return {};
    }

    state::ViewportEntityView localPlayer;
    localPlayer.choice   = "";
    localPlayer.label    = "LocalPlayer";
    localPlayer.x        = pose.x;
    localPlayer.y        = pose.y;
    localPlayer.z        = pose.z;
    localPlayer.height   = 1.8f;
    localPlayer.distance = 0.0f;
    localPlayer.recorder = true;
    localPlayer.player   = true;
    localPlayer.mob      = false;
    localPlayer.filter   = 0;
    return {std::move(localPlayer)};
}

void AndroidGameRuntime::enqueueGameTask(std::function<void(void* ci)> fn) {
    if (!fn || mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard lock(mTaskMutex);
    if (mStopping.load(std::memory_order_acquire)) {
        return;
    }
    if (mGameTasks.size() >= kMaxQueuedGameTasks) {
        mGameTasks.pop();
    }
    mGameTasks.push(std::move(fn));
}

void AndroidGameRuntime::drainGameTasks(void* ci) {
    std::queue<std::function<void(void* ci)>> local;
    {
        std::lock_guard lock(mTaskMutex);
        if (mGameTasks.empty()) return;
        local.swap(mGameTasks);
    }
    while (!local.empty()) {
        auto task = std::move(local.front());
        local.pop();
        if (!mStopping.load(std::memory_order_acquire) && task) {
            task(ci);
        }
    }
}

void AndroidGameRuntime::pollTopScreenName(void* ci) {
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isSanePtr(ci) || mCiSceneStackOff < 0 || !isCodePtrInImage(a.sceneStackGetTopScreenNameVa, a)
        || !isSaneAddr(a.vtableSceneStack)) {
        return;
    }

    void* ss = readField<void*>(ci, mCiSceneStackOff);
    if (!isSanePtr(ss)) {
        return;
    }
    uintptr_t const ssVt = readField<uintptr_t>(ss, 0);
    if (stripTag(ssVt) != stripTag(a.vtableSceneStack)) {
        return;
    }

    McLibcxxString raw  = reinterpret_cast<SceneStackGetTopScreenNameFn>(stripTag(a.sceneStackGetTopScreenNameVa))(ss);
    std::string    name = decodeAndFreeMcString(raw, mMcDeleteFn.load(std::memory_order_acquire));

    std::lock_guard lock(mScreenMutex);
    mTopScreen = std::move(name);
}

void AndroidGameRuntime::captureWorldsBasePath(void* mg, AndroidGameAnchors const& anchors) {
    if (mWorldsPathCaptured.load(std::memory_order_acquire) || !isSanePtr(mg) || anchors.llcGetBasePathSlot < 0) {
        return;
    }

    void* llc = getLevelListCachePtr(mg, anchors);
    if (!isSanePtr(llc)) {
        return;
    }

    uintptr_t const llcVt = readField<uintptr_t>(llc, 0);
    if (!isSaneAddr(llcVt)) {
        return;
    }

    uintptr_t const fn =
        readField<uintptr_t>(reinterpret_cast<void const*>(stripTag(llcVt)), anchors.llcGetBasePathSlot * 8);
    if (!isCodePtrInImage(fn, anchors)) {
        return;
    }

    using LlcGetBasePathFn = McLibcxxString (*)(void* llc);
    McLibcxxString raw     = reinterpret_cast<LlcGetBasePathFn>(stripTag(fn))(llc);
    std::string    base    = decodeAndFreeMcString(raw, mMcDeleteFn.load(std::memory_order_acquire));
    while (!base.empty() && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    if (base.empty()) {
        return;
    }

    std::filesystem::path p = core::util::utf8ToPath(base);
    if (p.filename() != "minecraftWorlds") {
        p /= "minecraftWorlds";
    }

    {
        std::lock_guard lock(mWorldsPathMutex);
        if (mWorldsBasePath.empty()) {
            mWorldsBasePath = std::move(p);
        }
    }
    mWorldsPathCaptured.store(true, std::memory_order_release);
}

bool AndroidGameRuntime::onClientInstanceUpdate(void* ci, bool a, bool b) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (isSanePtr(ci)) {
        mClientInstance.store(ci, std::memory_order_release);
    }

    auto orig = reinterpret_cast<CiUpdateFn>(mOrigUpdate.load(std::memory_order_acquire));
    bool ret  = orig ? orig(ci, a, b) : false;

    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(ci)) {
        return ret;
    }

    uint64_t const tick = mUpdateTicks.fetch_add(1u, std::memory_order_relaxed) + 1u;
    drainGameTasks(ci);

    AndroidGameAnchors const& anchors = mDetourAnchors;

    bool inGame = false;
    if (isCodePtrInImage(anchors.ciIsInGameVa, anchors)) {
        inGame = reinterpret_cast<CiBoolFn>(stripTag(anchors.ciIsInGameVa))(ci);
    } else if (isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        inGame = isSanePtr(reinterpret_cast<CiGetLocalPlayerFn>(stripTag(anchors.ciGetLocalPlayerVa))(ci));
    }
    mInWorld.store(inGame, std::memory_order_release);

    void* mg = getMinecraftGamePtr(ci, anchors);
    mInServer.store(isAnyServerActive(mg, anchors), std::memory_order_release);

    if (isCodePtrInImage(anchors.ciIsLeaveGameDoneVa, anchors)) {
        bool const leaveDone = reinterpret_cast<CiBoolFn>(stripTag(anchors.ciIsLeaveGameDoneVa))(ci);
        mIsLeaveGameDone.store(leaveDone, std::memory_order_release);
    }

    if (!mWorldsPathCaptured.load(std::memory_order_acquire) && (tick % 15u) == 1u && isSanePtr(mg)) {
        captureWorldsBasePath(mg, anchors);
    }

    void* lp = nullptr;
    if (inGame && isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        lp = reinterpret_cast<CiGetLocalPlayerFn>(stripTag(anchors.ciGetLocalPlayerVa))(ci);
    }

    if (inGame && isSanePtr(lp)) {
        void* svc = (anchors.actorStateVectorOff >= 0) ? readField<void*>(lp, anchors.actorStateVectorOff) : nullptr;
        void* rotComp = (anchors.actorRotationOff >= 0) ? readField<void*>(lp, anchors.actorRotationOff) : nullptr;

        CameraOverrideState ov{};
        bool const          overrideRequested = mCameraOverrideActive.load(std::memory_order_acquire);
        if (overrideRequested) {
            std::lock_guard lock(mOverrideMutex);
            ov = mCameraOverride;
        }

        if (ov.active) {
            if (isSanePtr(svc)) {
                StateVectorData sv{};
                sv.pos      = Vec3Data{ov.x, ov.y, ov.z};
                sv.posPrev  = sv.pos;
                sv.posDelta = Vec3Data{0.0f, 0.0f, 0.0f};
                writeField<StateVectorData>(svc, 0, sv);
            }
            if (isSanePtr(rotComp)) {
                ActorRotationData rot{};
                rot.pitch     = ov.pitch;
                rot.yaw       = ov.yaw;
                rot.prevPitch = ov.pitch;
                rot.prevYaw   = ov.yaw;
                writeField<ActorRotationData>(rotComp, 0, rot);
            }
        }

        AndroidLivePose pose{};
        bool            hasPose = false;
        if (isSanePtr(svc)) {
            Vec3Data const pos = readField<Vec3Data>(svc, 0);
            pose.x             = pos.x;
            pose.y             = pos.y;
            pose.z             = pos.z;
            hasPose            = true;
        }
        if (isSanePtr(rotComp)) {
            ActorRotationData const rot = readField<ActorRotationData>(rotComp, 0);
            pose.pitch                  = rot.pitch;
            pose.yaw                    = rot.yaw;
            hasPose                     = true;
        }
        pose.fov   = ov.active ? ov.fov : 70.0f;
        pose.valid = hasPose;

        std::lock_guard poseLock(mPoseMutex);
        mLivePose = pose;
    } else {
        std::lock_guard poseLock(mPoseMutex);
        mLivePose.valid = false;
    }

    if ((tick % 15u) == 1u) {
        pollTopScreenName(ci);
    }

    return ret;
}

void AndroidGameRuntime::onLevelTick(void* level) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<LevelTickFn>(mOrigLevelTick.load(std::memory_order_acquire));
    if (orig) {
        orig(level);
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return;
    }

    mLevelTicks.fetch_add(1u, std::memory_order_relaxed);
    uint32_t const packetsDelta = mPacketsSinceTick.exchange(0u, std::memory_order_acq_rel);

    TickCallback cb;
    {
        std::lock_guard lock(mTickCallbackMutex);
        cb = mTickCallback;
    }
    if (cb) {
        cb(1, packetsDelta);
    }
}

void AndroidGameRuntime::onLoopbackSend(void* sender, void* packet) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_relaxed)) {
        mObservedPackets.fetch_add(1u, std::memory_order_relaxed);
        mPacketsSinceTick.fetch_add(1u, std::memory_order_relaxed);
    }

    auto orig = reinterpret_cast<LoopbackSendFn>(mOrigLoopbackSend.load(std::memory_order_acquire));
    if (orig) {
        orig(sender, packet);
    }
}

uint32_t AndroidGameRuntime::onMinecraftScreenControllerTick(void* controller) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && isSanePtr(controller)) {
        int32_t const off = mDetourAnchors.mscScreenModelOff;
        if (off >= 0) {
            void* msm = readField<void*>(controller, off);
            if (isSanePtr(msm)) {
                mScreenModel.store(msm, std::memory_order_release);
            }
        }
    }

    auto orig = reinterpret_cast<MscTickFn>(mOrigMscTick.load(std::memory_order_acquire));
    return orig ? orig(controller) : 0u;
}

} // namespace playback::platform::android
