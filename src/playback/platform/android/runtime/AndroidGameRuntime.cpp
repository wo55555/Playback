#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/runtime/EntityComponentProbe.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/io/ReplayPackArchive.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/ThirdPersonPullBack.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/PlatformHost.h"
#include "playback/visuals/ReplayHudVisibility.h"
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
#include <charconv>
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
#include <unordered_set>
#include <utility>

namespace playback::platform::android {

namespace {

struct EnvApplyResult {
    AndroidGameRuntime::EnvApplyCallback const& onComplete;
    bool                                        applied{false};

    ~EnvApplyResult() {
        if (onComplete) onComplete(applied);
    }
};

using CiUpdateFn         = bool (*)(void* ci, bool a, bool b);
using CiBoolFn           = bool (*)(void* ci);
using CiVoidFn           = void (*)(void* ci);
using CiPtrFn            = void* (*)(void* ci);
using CiGetLocalPlayerFn = void* (*)(void* ci);
using MgBoolFn           = bool (*)(void* mg);
using MgPtrFn            = void* (*)(void* mg);
using MscTickFn          = uint32_t (*)(void* controller);
using ScHandleEventFn    = uint32_t (*)(void* ctrl, void* screenEvent);
using ScBind4Fn =
    bool (*)(void* ctrl, void const* bindingName, uint32_t bindingHash, void const* bindingNameOverride, void* bag);
using MsmLeaveScreenFn         = void (*)(void* model, std::string const* screenName, bool isTop);
using UiPropertyBagSetBoolFn   = void (*)(void* bag, char const* name, size_t len, bool const* val);
using UiPropertyBagSetStringFn = void (*)(void* bag, char const* name, size_t len, std::string const* val);
using LevelTickFn              = void (*)(void* level);
using ServerLevelSubTickFn     = void (*)(void* serverLevel);
using LoopbackSendFn           = void (*)(void* sender, void* packet);
using OptionsSetViewPerspFn    = void (*)(void* options, int perspective);
using OptionsGetBoolFn         = bool (*)(void* options);
using LrcCameraPosUpdaterFn    = void (*)(void* lrc, void* camState);
using LrpGetFovFn              = float (*)(void* lrp, float alpha, bool applyEffects);
using DimensionGetTimeOfDayFn  = float (*)(void* dim, int32_t time, float alpha);
using LrpTickRainFn            = void (*)(void* lrp);
using TheEndDimensionTickFn    = void (*)(void* dim);
using ContainerIsStillValidFn  = bool (*)(void* ctrl);
using ScreenViewRenderFn       = void (*)(void* screen, void* uiRenderContext);
using ParticleEngineTickFn     = void (*)(void* engine, float deltaSeconds, bool paused);
using LrcRenderSkyFn           = void (*)(void*, void*, void*, void*);
using LrcRenderCloudsFn        = void (*)(void*);
using SceneClearPassCreateFn =
    void* (*)(void* graph, void const* name, void* resource, void* colorClear, void* depthStencilClear);
using BgfxGlSubmitFn                   = void (*)(void* self, void* renderFrame, void* clearQuad, void* textBlitter);
using BgfxGlContextResizeFn            = void (*)(void*, uint32_t, uint32_t, uint32_t);
using McUpdateGraphicsFn               = void (*)(void* mg, void const* ci, void const* timer);
using GameRendererRenderCurrentFrameFn = void (*)(void* gr, float partialTick);
using ClientInstanceOnTickFn           = void (*)(void* ci, int nTick, int maxTick);
using TimerAdvanceTimeFn               = void (*)(void* timer, float maxDelta, bool isSim);
using CiSetThrottlingFn                = void (*)(void* ci, bool enabled, int32_t tickFreq, float renderFreq);
using GameRendererSetLowFreqUIRenderFn = void (*)(void* gr, bool lowFreq);
using ParticleClearFn                  = void (*)(void* engine);
using RenderChunkVoidFn                = void (*)(void* obj);
using RenderChunkEndRebuildFn          = uintptr_t (*)(
    void*     renderChunkShared,
    uintptr_t a1,
    uintptr_t a2,
    uintptr_t a3,
    uintptr_t a4,
    uintptr_t a5,
    uintptr_t a6,
    uintptr_t a7
);
using SsfUpdateFn                    = void (*)(void* ssf, float dt);
using SsfLoadFromMemoryFn            = bool (*)(void*, void const*, char const*, uint64_t);
using SsfUpdateThunkFn               = int (*)(void* ssf);
using SsfStreamPauseFn               = uintptr_t (*)(void* ssf, uintptr_t a1, uintptr_t a2, uintptr_t a3);
using ActorGetSpatialNetworkDataFn   = void* (*)(void const* actor);
using ActorRenderDispatcherRender6Fn = void (*)(
    void*       self,
    void*       ctx,
    void*       actor,
    void const* cameraTargetPos,
    void const* pos,
    void const* rot,
    bool        ignoreLighting
);
using ActorRenderDispatcherRender5Fn =
    void (*)(void* self, void* ctx, void* actor, void const* pos, void const* rot, bool ignoreLighting);
using ActorRenderDispatcherRender3Fn = void (*)(void* self, void* ctx, void* actor, bool ignoreLighting);
using SubChunkResetLightsFn          = void (*)(void* subChunk, bool resetBlockLight, bool resetSkyLight);
using SubChunkBlockResetFn    = void (*)(void* subChunk, void const* block, bool resetBlockLight, bool resetSkyLight);
using LevelChunkGetSubChunkFn = void* (*)(void* levelChunk, int16_t absY);
using RprVoidFn               = void (*)(void* rpr);
using ExtractRenderTextObjectsFn = AndroidGameRuntime::RawOpaqueVector (*)(
    void*                        self,
    void*                        font,
    void*                        tessellator,
    void*                        actor,
    void const*                  str,
    AndroidGameRuntime::RawVec3  camTargetPos,
    float                        a,
    AndroidGameRuntime::RawColor color
);
using McBoolFn            = bool (*)(void* mc);
using McSetSimTimePauseFn = void (*)(void* mc, bool paused);
using McSetSimTimeScaleFn = void (*)(void* mc, float scale);
using LevelSetTimeFn      = void (*)(void* level, int ticks);
// int(Actor*). Missing the DimensionTypeComponent aborts, so the call is gated by a
// fault-safe probe of the same entt layout (final load is `ldr w0, [x8, x9, lsl #2]`).
using DimensionTypeGetterFn        = int32_t (*)(void* actor);
using DeleteVoidFn                 = void (*)(void* ptr);
using CreatePacketFn               = AndroidGameRuntime::RawSharedPtr (*)(int packetId);
using PacketGetIdFn                = int (*)(void const* pkt);
using PacketGetSerializationModeFn = uint32_t (*)(void const* pkt);
using PacketWriteFn                = void (*)(void const* pkt, void* binaryStream);
using DispatcherHandleFn =
    void (*)(void const* dispatcher, void const* netId, void* callback, AndroidGameRuntime::RawSharedPtr* pktSp);

constexpr size_t   kMaxQueuedGameTasks       = 2048;
constexpr size_t   kMaxCleanupGameTasks      = kMaxQueuedGameTasks + 8;
constexpr size_t   kMaxSerializedPacketBytes = 32u * 1024u * 1024u;
constexpr float    kMinSimTimeScale          = 0.05f;
constexpr float    kMaxSimTimeScale          = 8.0f;
constexpr uint32_t kActorUniqueIdComponentId = 0x18F957AFu;
constexpr uint32_t kActorTypeComponentId     = 0x4F6BA419u;
constexpr uint32_t kActorGameTypeComponentId = 0x88D3EDDFu;
constexpr int32_t  kGameTypeSpectator        = 6;

inline void* loadOrigPtr(void* const& slot) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    return __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
#else
    return slot;
#endif
}

inline void clearOrigPtr(void*& slot) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    __atomic_store_n(&slot, nullptr, __ATOMIC_RELEASE);
#else
    slot = nullptr;
#endif
}

struct Vec2Data {
    float x{0.0f};
    float y{0.0f};
};
static_assert(sizeof(Vec2Data) == 8, "Vec2Data size mismatch");

using LpApplyTurnDeltaFn = void (*)(void* lp, Vec2Data const* delta);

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

    McLibcxxString() noexcept                        = default;
    McLibcxxString(McLibcxxString const&)            = delete;
    McLibcxxString& operator=(McLibcxxString const&) = delete;
    ~McLibcxxString() noexcept {}
};
static_assert(sizeof(McLibcxxString) == 24, "McLibcxxString must match libc++ std::string size");

// BlockSource::clip borrows a libc++ function and invokes __f_->operator() at vtable +0x30.
using CheckBlockFn = bool (*)(void const*, void const*, void const*, bool const*);
constexpr CheckBlockFn kCheckBlockVtable[7] =
    {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, [](void const*, void const*, void const*, bool const*) {
         return true;
     }};
constexpr CheckBlockFn const* kCheckBlockVptr = kCheckBlockVtable;
struct alignas(16) McLibcxxFunction {
    uint8_t                    buffer[32]{};
    CheckBlockFn const* const* function = &kCheckBlockVptr;
};
static_assert(offsetof(McLibcxxFunction, function) == 0x20);

// AAPCS64 returns this aggregate indirectly through x8, leaving x0 for BlockSource*.
struct McHitResult {
    alignas(8) uint8_t hit[0x88];
};
static_assert(sizeof(McHitResult) == 0x88 && sizeof(ports::RuntimeVec3) == 12);
using ClipFn = McHitResult (*)(
    void*,
    ports::RuntimeVec3 const&,
    ports::RuntimeVec3 const&,
    bool,
    int,
    int,
    bool,
    bool,
    void*,
    McLibcxxFunction const&,
    bool
);

float rayDistance(ports::RuntimeVec3 a, ports::RuntimeVec3 b) noexcept {
    float const dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

using RprPathFn = void (*)(void* rpr, McLibcxxString const* worldPath);

// Matches Bedrock::Result<void> (0x48 bytes, non-trivial dtor for AAPCS64 x8 sret).
// Success iff (bytes[0x40] & 1) != 0.
struct alignas(8) RawResult {
    uint8_t bytes[0x48]{};

    RawResult() noexcept                            = default;
    RawResult(RawResult const&) noexcept            = default;
    RawResult(RawResult&&) noexcept                 = default;
    RawResult& operator=(RawResult const&) noexcept = default;
    RawResult& operator=(RawResult&&) noexcept      = default;
    ~RawResult() noexcept {}
};
static_assert(sizeof(RawResult) == 0x48, "RawResult must be 0x48 bytes");
static_assert(
    !std::is_trivially_destructible_v<RawResult>,
    "RawResult must be non-trivially destructible for AAPCS64 x8 sret"
);

using PacketReadFn        = RawResult (*)(void* pkt, void* robs);
using PacketReadWithCtxFn = RawResult (*)(void*, void*, void const*);

struct ReadPacketCapture {
    void*       packet{};
    std::string bytes;
    bool        valid{};
    bool        decodedWithoutCapture{};
    bool        oversized{};
};
thread_local ReadPacketCapture gReadPacket;

// Matches Minecraft ReadOnlyBinaryStream layout (0x40 bytes) on Android ARM64 libc++.
struct McReadOnlyBinaryStream {
    uintptr_t        vptr{0};
    McLibcxxString   mOwnedBuffer{};
    std::string_view mView{};
    size_t           mReadPointer{0};
    bool             mHasOverflowed{false};
};
static_assert(sizeof(McReadOnlyBinaryStream) == 0x40, "McReadOnlyBinaryStream size mismatch");
static_assert(offsetof(McReadOnlyBinaryStream, mView) == 0x20, "McReadOnlyBinaryStream::mView offset mismatch");
static_assert(
    offsetof(McReadOnlyBinaryStream, mReadPointer) == 0x30,
    "McReadOnlyBinaryStream::mReadPointer offset mismatch"
);
static_assert(
    offsetof(McReadOnlyBinaryStream, mHasOverflowed) == 0x38,
    "McReadOnlyBinaryStream::mHasOverflowed offset mismatch"
);

// Matches Minecraft BinaryStream layout (0x48 bytes) on Android ARM64 libc++.
struct McBinaryStream {
    uintptr_t        vptr{0};
    McLibcxxString   mOwnedBuffer{};
    std::string_view mView{};
    size_t           mReadPointer{0};
    bool             mHasOverflowed{false};
    McLibcxxString*  mBuffer{nullptr};
};
static_assert(sizeof(McBinaryStream) == 0x48, "McBinaryStream size mismatch");
static_assert(offsetof(McBinaryStream, mView) == 0x20, "McBinaryStream::mView offset mismatch");
static_assert(offsetof(McBinaryStream, mReadPointer) == 0x30, "McBinaryStream::mReadPointer offset mismatch");
static_assert(offsetof(McBinaryStream, mHasOverflowed) == 0x38, "McBinaryStream::mHasOverflowed offset mismatch");
static_assert(offsetof(McBinaryStream, mBuffer) == 0x40, "McBinaryStream::mBuffer offset mismatch");
static_assert(
    sizeof(std::shared_ptr<void>) == sizeof(AndroidGameRuntime::RawSharedPtr),
    "RawSharedPtr must match std::shared_ptr<void> size"
);

struct ProxyDispatcher {
    void const* const* vtable{nullptr};
    void const*        origHandler{nullptr};
    DispatcherHandleFn origHandleFn{nullptr};
    int32_t            handlerOff{-1};
};

struct ProxyPacketVtable {
    static constexpr uintptr_t kMagic    = 0x5042524541445654ULL;
    static constexpr int       kCapacity = 64;

    uintptr_t           magic{kMagic};
    uintptr_t           origVtable{};
    PacketReadWithCtxFn origReadWithCtxFn{};
    uintptr_t           offsetToTop{};
    uintptr_t           typeInfo{};
    uintptr_t           slots[kCapacity]{};
};
static_assert(offsetof(ProxyPacketVtable, slots) - offsetof(ProxyPacketVtable, offsetToTop) == 16);
static_assert(offsetof(ProxyPacketVtable, slots) - offsetof(ProxyPacketVtable, typeInfo) == 8);

struct ScopedAtomicPtr {
    std::atomic<void*>& target;

    ScopedAtomicPtr(std::atomic<void*>& t, void* v) noexcept : target(t) { target.store(v, std::memory_order_release); }
    ~ScopedAtomicPtr() noexcept { target.store(nullptr, std::memory_order_release); }

    ScopedAtomicPtr(ScopedAtomicPtr const&)            = delete;
    ScopedAtomicPtr& operator=(ScopedAtomicPtr const&) = delete;
};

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

[[nodiscard]] inline bool isSaneAddr(uintptr_t p) noexcept { return mc::stripTag(p) >= 0x10000ULL; }

[[nodiscard]] inline bool isSanePtr(void const* p) noexcept { return isSaneAddr(reinterpret_cast<uintptr_t>(p)); }

[[nodiscard]] inline bool isCodePtrInImage(uintptr_t va, AndroidGameAnchors const& anchors) noexcept {
    uintptr_t const clean = mc::stripTag(va);
    if (clean < 0x10000ULL) return false;
    if (anchors.textStart != 0 && anchors.textEnd > anchors.textStart) {
        return clean >= mc::stripTag(anchors.textStart) && clean < mc::stripTag(anchors.textEnd);
    }
    return true;
}

struct McStringByteInput {
    void*       vptr;
    uint64_t    cursor;
    char const* data;
    uint64_t    size;
};
static_assert(sizeof(McStringByteInput) == 32);

// Non-trivial destructors select AAPCS64 x8 sret. The game destructors run via separate guards.
struct McCompoundTagSret {
    void* ptr{nullptr};
    ~McCompoundTagSret() noexcept {}
};
static_assert(sizeof(McCompoundTagSret) == 8);
static_assert(!std::is_trivially_destructible_v<McCompoundTagSret>);

struct McItemStackSret {
    alignas(8) uint8_t bytes[0x98]{};
    ~McItemStackSret() noexcept {}
};
static_assert(sizeof(McItemStackSret) == 0x98);
static_assert(!std::is_trivially_destructible_v<McItemStackSret>);

// Returned directly in w0/x1. The resolved block is borrowed from the game.
struct McTryGetBlockResult {
    int32_t     state{0};
    uint32_t    pad{0};
    void const* block{nullptr};
};
static_assert(sizeof(McTryGetBlockResult) == 16 && std::is_trivially_copyable_v<McTryGetBlockResult>);

[[nodiscard]] bool isValidVtable(uintptr_t va, AndroidGameAnchors const& a) noexcept {
    uintptr_t const ptr = mc::stripTag(va);
    if (!isSaneAddr(ptr) || ptr % alignof(void*) != 0) return false;
    return !a.imageSize || (ptr >= mc::stripTag(a.loadBias) && ptr - mc::stripTag(a.loadBias) < a.imageSize);
}

[[nodiscard]] bool hasPersistentNbtHooks(AndroidGameAnchors const& a) noexcept {
    return isValidVtable(a.vtableStringByteInput, a) && isValidVtable(a.vtableCompoundTag, a)
        && isCodePtrInImage(a.nbtIoReadVa, a) && isCodePtrInImage(a.compoundTagDeletingDtorVa, a);
}

using McDestructor = void (*)(void*);
using McTagOwner   = std::unique_ptr<void, McDestructor>;

[[nodiscard]] McTagOwner readPersistentTag(AndroidGameAnchors const& a, std::string_view bytes) {
    auto const destroy = reinterpret_cast<McDestructor>(mc::stripTag(a.compoundTagDeletingDtorVa));
    if (bytes.empty()) return {nullptr, destroy};
    McStringByteInput
        input{reinterpret_cast<void*>(mc::stripTag(a.vtableStringByteInput)), 0, bytes.data(), bytes.size()};
    using Read     = McCompoundTagSret (*)(McStringByteInput*);
    auto const tag = reinterpret_cast<Read>(mc::stripTag(a.nbtIoReadVa))(&input);
    return {tag.ptr, destroy};
}

// Copies [address, address + bytes) without ever raising. process_vm_readv returns EFAULT for an
// unmapped page instead of delivering SIGSEGV, which Breakpad would otherwise swallow while leaving
// the game thread dead. A short or failed read is a miss, never a signal.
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

[[nodiscard]] std::string
extractAndFreeMcPacketBuffer(McLibcxxString& raw, void* deleteFnPtr, bool* outOversized = nullptr) {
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

// Mirrors libc++ std::__shared_weak_count::__release_shared() directly so both object
// destruction (vtable[2]) and control-block deallocation (vtable[3]) run in libminecraftpe.so.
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

struct ScopedMcSharedPtr {
    AndroidGameRuntime::RawSharedPtr sp{};

    explicit ScopedMcSharedPtr(AndroidGameRuntime::RawSharedPtr raw) noexcept : sp(raw) {}
    ~ScopedMcSharedPtr() noexcept { releaseMcSharedPtr(sp); }

    ScopedMcSharedPtr(ScopedMcSharedPtr const&)            = delete;
    ScopedMcSharedPtr& operator=(ScopedMcSharedPtr const&) = delete;
};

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
serializePacket(void const* pkt, AndroidGameAnchors const& a, void* deleteFnPtr, bool* outOversized = nullptr) {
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
        if (auto* host = ports::tryPlatformHost()) {
            host->log(
                ports::LogLevel::Warn,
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

thread_local bool gDrivingFmodNrtUpdate = false;

struct FmodDriveScopeGuard {
    bool prev{false};
    FmodDriveScopeGuard() noexcept : prev(gDrivingFmodNrtUpdate) { gDrivingFmodNrtUpdate = true; }
    ~FmodDriveScopeGuard() noexcept { gDrivingFmodNrtUpdate = prev; }

    FmodDriveScopeGuard(FmodDriveScopeGuard const&)            = delete;
    FmodDriveScopeGuard& operator=(FmodDriveScopeGuard const&) = delete;
};

[[nodiscard]] void* getLevelListCachePtr(void* mg, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(mg)) {
        return nullptr;
    }
    void* llc = nullptr;
    if (isCodePtrInImage(a.mgGetLevelListCacheVa, a)) {
        llc = reinterpret_cast<MgPtrFn>(mc::stripTag(a.mgGetLevelListCacheVa))(mg);
    }
    if (!isSanePtr(llc) && a.mgLevelListCacheOff >= 0) {
        llc = readField<void*>(mg, a.mgLevelListCacheOff);
    }
    return isSanePtr(llc) ? llc : nullptr;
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

[[nodiscard]] bool isAnyServerActive(void* mg, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(mg)) return false;
    if (hasLocalServerInstance(mg, a) || reportsInServer(mg, a)) return true;
    // Launch and deletion must also wait for integrated server startup/teardown.
    if (a.mgGameServerStartupOff < 0 || !isCodePtrInImage(a.igssCanStartLocalServerVa, a)) return false;
    void* igss = reinterpret_cast<uint8_t*>(mg) + a.mgGameServerStartupOff;
    return !reinterpret_cast<MgBoolFn>(mc::stripTag(a.igssCanStartLocalServerVa))(igss);
}

template <typename T>
[[nodiscard]] std::optional<T> probeEnttActorComponent(uintptr_t actor, uint32_t typeId) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    auto const load64 = [](uintptr_t address, uint64_t& out) noexcept -> bool {
        return readProcessMemory(address, sizeof(out), &out);
    };
    auto const load32 = [](uintptr_t address, uint32_t& out) noexcept -> bool {
        return readProcessMemory(address, sizeof(out), &out);
    };

    uint64_t registry = 0;
    uint32_t entityId = 0;
    if (!load64(actor + 0x10u, registry) || !load32(actor + 0x18u, entityId) || registry == 0) {
        return std::nullopt;
    }

    uint64_t buckets    = 0;
    uint64_t bucketsEnd = 0;
    if (!load64(registry + 0x38u, buckets) || !load64(registry + 0x40u, bucketsEnd) || buckets == 0
        || bucketsEnd < buckets) {
        return std::nullopt;
    }
    uint64_t const span = bucketsEnd - buckets;
    if ((span & 7u) != 0) {
        return std::nullopt;
    }
    uint32_t const bucketCount = static_cast<uint32_t>(span >> 3);
    if (bucketCount < 2u || (bucketCount & (bucketCount - 1u)) != 0) {
        return std::nullopt;
    }

    uint64_t const mask = static_cast<uint64_t>(bucketCount - 1u) & static_cast<uint64_t>(typeId);
    uint64_t       node = 0;
    if (!load64(buckets + mask * 8u, node)) {
        return std::nullopt;
    }

    uint64_t entities = 0;
    if (!load64(registry + 0x50u, entities) || entities == 0) {
        return std::nullopt;
    }

    bool     found = false;
    uint64_t entry = 0;
    for (uint32_t steps = 0; steps < kMaxComponentProbeNodes && node != kEnttNullNode; ++steps) {
        if (node > (std::numeric_limits<uint64_t>::max() / 32u)
            || entities > std::numeric_limits<uint64_t>::max() - node * 32u) {
            return std::nullopt;
        }
        entry            = entities + node * 32u;
        uint32_t foundId = 0;
        if (!load32(entry + 8u, foundId)) {
            return std::nullopt;
        }
        if (foundId == typeId) {
            found = true;
            break;
        }
        if (!load64(entry, node)) {
            return std::nullopt;
        }
    }
    if (!found) {
        return std::nullopt;
    }

    uint64_t tombstone = 0;
    if (!load64(registry + 0x58u, tombstone) || entry == tombstone) {
        return std::nullopt;
    }

    uint64_t pool = 0;
    if (!load64(entry + 0x10u, pool) || pool == 0) {
        return std::nullopt;
    }

    uint64_t pages    = 0;
    uint64_t pagesEnd = 0;
    if (!load64(pool + 8u, pages) || !load64(pool + 0x10u, pagesEnd) || pages == 0 || pagesEnd < pages) {
        return std::nullopt;
    }
    uint64_t const pageSpan = pagesEnd - pages;
    if ((pageSpan & 7u) != 0) {
        return std::nullopt;
    }
    uint64_t const pageCount = pageSpan >> 3;
    uint64_t const pageIndex = (static_cast<uint64_t>(entityId) >> 11) & 0x7Fu;
    if (pageIndex >= pageCount) {
        return std::nullopt;
    }

    uint64_t page = 0;
    if (!load64(pages + pageIndex * 8u, page) || page == 0) {
        return std::nullopt;
    }

    uint32_t raw = 0;
    if (!load32(page + static_cast<uint64_t>(entityId & 0x7FFu) * 4u, raw)) {
        return std::nullopt;
    }
    if ((raw ^ (entityId & 0xFFFC0000u)) > 0x3FFFEu) {
        return std::nullopt;
    }

    uint64_t dense = 0;
    if (!load64(pool + 0x50u, dense) || dense == 0) {
        return std::nullopt;
    }

    uint64_t const groupOffset = static_cast<uint64_t>(raw >> 4) & 0x3FF8u;
    if (dense > std::numeric_limits<uint64_t>::max() - groupOffset) {
        return std::nullopt;
    }
    uint64_t group = 0;
    if (!load64(dense + groupOffset, group) || group == 0) {
        return std::nullopt;
    }

    uint64_t const elemOffset = static_cast<uint64_t>(raw & 0x7Fu) * sizeof(T);
    if (group > std::numeric_limits<uint64_t>::max() - elemOffset) {
        return std::nullopt;
    }
    T value{};
    if (!readProcessMemory(group + elemOffset, sizeof(value), &value)) {
        return std::nullopt;
    }
    return value;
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

[[nodiscard]] uintptr_t
resolveRprVtableFn(void* rpr, int slot, uintptr_t expectedVa, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(rpr) || slot < 0 || !isSaneAddr(a.vtableResourcePackRepository)) return 0;
    uintptr_t const vt = mc::stripTag(readField<uintptr_t>(rpr, 0));
    if (vt != mc::stripTag(a.vtableResourcePackRepository)) return 0;
    uintptr_t const fn = readField<uintptr_t>(reinterpret_cast<void const*>(vt), slot * 8);
    return isCodePtrInImage(fn, a) && mc::stripTag(fn) == mc::stripTag(expectedVa) ? mc::stripTag(fn) : 0;
}

// ARM64 PackIdVersion: mce::UUID, SemVersion with two non-owning StaticOptimizedStrings, PackType.
// Only represent exact numeric versions; never substitute an any-version lookup.
alignas(8) constexpr char kEmptyPackLabel[] = "";
struct ReplayPackIdentity {
    uint64_t    uuid[2]{};
    uint16_t    version[3]{};
    bool        valid{true};
    bool        anyVersion{false};
    char const* preRelease{kEmptyPackLabel};
    char const* buildMeta{kEmptyPackLabel};
    int8_t      type{6}; // PackType::Resources
};
static_assert(offsetof(ReplayPackIdentity, type) == 40 && sizeof(ReplayPackIdentity) == 48);

[[nodiscard]] bool parseReplayPackKey(std::string_view key, ReplayPackIdentity& id) {
    if (key.size() < 42 || key[36] != '_') return false;
    size_t digit = 0;
    for (size_t i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (key[i] != '-') return false;
            continue;
        }
        auto const nibble = std::string_view("0123456789abcdef").find(key[i]);
        if (nibble == std::string_view::npos) return false;
        auto& word = id.uuid[digit++ / 16];
        word       = (word << 4) | nibble;
    }
    auto const* cursor = key.data() + 37;
    auto const* end    = key.data() + key.size();
    for (size_t i = 0; i < 3; ++i) {
        if (i && (cursor == end || *cursor++ != '.')) return false;
        auto const [next, ec] = std::from_chars(cursor, end, id.version[i]);
        if (ec != std::errc{}) return false;
        cursor = next;
    }
    return cursor == end;
}

[[nodiscard]] bool collectReplayPackIdentities(
    core::io::packs::PreparedPackMount const& mount,
    std::vector<ReplayPackIdentity>&          expected
) {
    auto missing = mount.index.keys;
    if (missing.empty() || missing.size() != mount.index.folders.size()) return false;
    for (auto const& folder : mount.index.folders) {
        auto const key = core::io::packs::manifestKey(mount.embeddedDir / folder);
        if (!key || !missing.erase(*key) || !parseReplayPackKey(*key, expected.emplace_back())) return false;
    }
    return missing.empty();
}

[[nodiscard]] bool canVerifyReplayPacks(AndroidGameAnchors const& a) noexcept {
    return a.rprIsResourcePackLoadedSlot >= 0 && a.rprIsResourcePackLoadedVa != 0;
}

[[nodiscard]] bool repositoryMatchesReplayPacks(
    void*                                  repository,
    AndroidGameAnchors const&              a,
    std::vector<ReplayPackIdentity> const& expected,
    bool                                   shouldBeLoaded
) {
    if (!repository || !canVerifyReplayPacks(a)) return false;
    using IsResourcePackLoaded = bool (*)(void*, ReplayPackIdentity const*, uint8_t const*);
    auto const loaded          = reinterpret_cast<IsResourcePackLoaded>(
        resolveRprVtableFn(repository, a.rprIsResourcePackLoadedSlot, a.rprIsResourcePackLoadedVa, a)
    );
    constexpr uint8_t worldOrigin = 5; // PackOrigin::World, excluding installed/cache duplicates.
    return loaded && !expected.empty() && std::all_of(expected.begin(), expected.end(), [&](auto const& id) {
               return loaded(repository, &id, &worldOrigin) == shouldBeLoaded;
           });
}

[[nodiscard]] bool
prepareWorldPackDir(std::filesystem::path const& mountDir, std::filesystem::path const& embeddedDir) noexcept {
    std::error_code             ec;
    std::filesystem::path const worldPacksDir = mountDir / "resource_packs";
    auto const                  status        = std::filesystem::symlink_status(worldPacksDir, ec);
    if (!ec && status.type() != std::filesystem::file_type::not_found) {
        std::filesystem::remove_all(worldPacksDir, ec);
    }
    ec.clear();
    std::filesystem::create_directory_symlink(embeddedDir, worldPacksDir, ec);
    if (!ec) {
        return true;
    }
    ec.clear();
    std::filesystem::rename(embeddedDir, worldPacksDir, ec);
    return !ec;
}

void restoreWorldPackDir(std::filesystem::path const& mountDir) noexcept {
    std::error_code             ec;
    std::filesystem::path const worldPacksDir = mountDir / "resource_packs";
    std::filesystem::path const embeddedDir   = mountDir / "embedded";
    auto const                  status        = std::filesystem::symlink_status(worldPacksDir, ec);
    if (ec || status.type() == std::filesystem::file_type::not_found) {
        return;
    }
    if (status.type() == std::filesystem::file_type::symlink) {
        std::filesystem::remove(worldPacksDir, ec);
        return;
    }
    if (!std::filesystem::exists(embeddedDir, ec)) {
        ec.clear();
        std::filesystem::rename(worldPacksDir, embeddedDir, ec);
    }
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

constexpr uint32_t fnv1a32(std::string_view s) noexcept {
    uint32_t hash = 0x811c9dc5u;
    for (char const ch : s) {
        hash ^= static_cast<uint8_t>(ch);
        hash *= 0x01000193u;
    }
    return hash;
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

void* sceneClearPassCreateDetour(
    void*       graph,
    void const* name,
    void*       resource,
    void*       colorClear,
    void*       depthStencilClear
) {
    return AndroidGameRuntime::instance().onSceneClearPassCreate(graph, name, resource, colorClear, depthStencilClear);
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
#endif

// PreLoader can free a trampoline inside unhook. Count waiters separately from
// leases so they can resume at the restored entry point after the patch is gone.
struct HookHandle;
struct RuntimeDispatch {
    std::mutex              mutex;
    std::condition_variable changed;
    std::atomic<unsigned>   active{0};
    std::atomic<bool>       admitting{true};
    unsigned                leases{};
    HookHandle*             installed{};
};
auto&                 gDispatch = *new RuntimeDispatch;
thread_local unsigned gLeaseDepth{};

struct DispatchRoute {
    void*  restored{};
    void** dormantOriginal{};
};

struct TrampolineLease {
    bool  leased{};
    void* bypass{};

    explicit TrampolineLease(DispatchRoute const* route = nullptr) {
        ++gDispatch.active;
        std::unique_lock lock(gDispatch.mutex);
        // A nested detour must be allowed to finish its parent's lease.
        gDispatch.changed.wait(lock, [] { return gDispatch.admitting.load() || gLeaseDepth; });
        if (route && route->restored) {
            bypass = route->restored;
            return;
        }
        ++gLeaseDepth;
        ++gDispatch.leases;
        leased = true;
        if (route && route->dormantOriginal) bypass = loadOrigPtr(*route->dormantOriginal);
    }
    ~TrampolineLease() {
        std::lock_guard lock(gDispatch.mutex);
        if (leased) {
            --gLeaseDepth;
            if (--gDispatch.leases == 0) gDispatch.changed.notify_all();
        }
        --gDispatch.active;
    }
    TrampolineLease(TrampolineLease const&)            = delete;
    TrampolineLease& operator=(TrampolineLease const&) = delete;
};

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
struct HookEntry {
    pl::memory::FuncPtr detour;
    DispatchRoute*      route;
};

template <auto Fn>
struct RuntimeEntry;
template <class R, class... Args, R (*Fn)(Args...)>
struct RuntimeEntry<Fn> {
    static inline DispatchRoute route{};
    static R                    dispatch(Args... args) {
        TrampolineLease lease(&route);
        if (lease.bypass) return reinterpret_cast<decltype(Fn)>(lease.bypass)(args...);
        return Fn(args...);
    }
};

template <auto Fn>
HookEntry hookEntry() {
    return {reinterpret_cast<pl::memory::FuncPtr>(&RuntimeEntry<Fn>::dispatch), &RuntimeEntry<Fn>::route};
}

template <size_t Index>
bool containerIsStillValidDetour(void* ctrl) {
    return AndroidGameRuntime::instance().onContainerIsStillValid(Index, ctrl);
}

template <size_t... Indices>
std::array<HookEntry, sizeof...(Indices)>
makeContainerIsStillValidTrampolines(std::index_sequence<Indices...>) noexcept {
    return {hookEntry<&containerIsStillValidDetour<Indices>>()...};
}

auto const kContainerIsStillValidTrampolines =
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
// Slots have singleton lifetime. Never transfer an installed registration into
// a temporary whose destructor cannot report an unhook failure.
struct HookHandle {
    pl::memory::FuncPtr target{};
    HookEntry           entry{};
    void**              original{};
    HookHandle*         next{};

    [[nodiscard]] bool tryUnhook() {
        // Caller owns the dispatch lock and has drained all trampoline users.
        if (!target) return true;
        if (!pl::memory::unhook(target, entry.detour)) return false;
        *entry.route = {target, nullptr};
        clearOrigPtr(*original);
        auto** link = &gDispatch.installed;
        while (*link != this) link = &(*link)->next;
        *link  = next;
        target = nullptr;
        return true;
    }

    void reset() {
        std::unique_lock lock(gDispatch.mutex);
        if (!target) return;
        entry.route->dormantOriginal = original;
        if (!gDispatch.admitting.exchange(false)) return;
        // Optional disables can run inside an update, or with a feature lock
        // held. Never wait for our own lease; retain the registration for retry.
        bool const idle     = !gLeaseDepth && gDispatch.changed.wait_for(lock, std::chrono::milliseconds(20), [] {
            return gDispatch.leases == 0;
        });
        bool const removed  = idle && tryUnhook();
        gDispatch.admitting = true;
        gDispatch.changed.notify_all();
        lock.unlock();
        if (!removed) ports::logWarn("AndroidGameRuntime: optional hook retained for retry");
    }

    bool install(pl::memory::FuncPtr address, HookEntry replacement, void** slot, pl::memory::HookPriority priority) {
        std::unique_lock lock(gDispatch.mutex);
        if (!gDispatch.admitting) return false;
        if (target) {
            if (target != address || entry.detour != replacement.detour || !loadOrigPtr(*original)) return false;
            entry.route->dormantOriginal = nullptr;
            return true;
        }
        clearOrigPtr(*slot);
        if (pl::memory::hook(address, replacement.detour, slot, priority) != 0) return false;
        target              = address;
        entry               = replacement;
        original            = slot;
        *entry.route        = {};
        next                = gDispatch.installed;
        gDispatch.installed = this;
        if (loadOrigPtr(*slot)) return true;
        lock.unlock();
        reset();
        return false;
    }
};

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
        ports::logWarn("AndroidGameRuntime: {} anchor unresolved; hook skipped", name);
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
    ports::logWarn("AndroidGameRuntime: failed to hook {}", name);
    return false;
}
#endif

} // namespace

struct AndroidGameRuntime::PackOwnership {
    std::vector<ReplayPackIdentity> identities;
};

struct AndroidGameRuntime::HookOwner {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    HookHandle updateHook, levelTickHook, packetHook, mscTickHook, smscTickHook, serverSubTickHook;
    HookHandle createPacketHook, optionsGetHideHudHook, scHandleEventHook, scBind4Hook, hscTickHook;
    HookHandle lrcCameraPosUpdaterHook, lrpGetFovHook, dimensionGetTimeOfDayHook, lrpTickRainHook;
    HookHandle theEndDimensionTickHook, extractRenderTextObjectsHook, screenViewRenderHook, particleEngineTickHook;
    HookHandle sceneClearPassCreateHook, lrcRenderSkyHook, lrcRenderCloudsHook;
    HookHandle bgfxGlSubmitHook, bgfxGlContextResizeHook, mcUpdateGraphicsHook, timerAdvanceTimeHook;
    HookHandle clientInstanceOnTickHook, gameRendererRenderCurrentFrameHook, renderChunkEndRebuildHook;
    HookHandle ssfUpdateHook, ssfLoadFromMemoryHook, ssfUpdateThunkHook, ssfStreamPauseHook;
    HookHandle actorRenderDispatcherRender6Hook, actorRenderDispatcherRender5Hook, actorRenderDispatcherRender3Hook;
    std::array<HookHandle, AndroidGameRuntime::kMaxContainerKeepOpenHooks> containerIsStillValidHooks;
#endif

    [[nodiscard]] bool tryUnhook() {
        std::unique_lock lock(gDispatch.mutex);
        if (!gDispatch.admitting.exchange(false)) return false;
        bool ok = !gLeaseDepth && gDispatch.changed.wait_for(lock, std::chrono::milliseconds(1000), [] {
            return gDispatch.leases == 0;
        });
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
};

// Permanent storage for per-dispatcher proxy wrappers.
// Elements live in a deque and are never removed on shutdown so any already-created
// in-flight Packet can still safely restore and forward to its original handler.
struct AndroidGameRuntime::ProxyRegistry {
    std::shared_mutex                                 mutex;
    std::deque<ProxyDispatcher>                       storage;
    std::unordered_map<void const*, ProxyDispatcher*> byOriginal;
    std::deque<ProxyPacketVtable>                     packetTables;
    std::unordered_map<uintptr_t, ProxyPacketVtable*> packetByOriginal;
    std::unordered_set<uintptr_t>                     packetVtables;

    static ProxyPacketVtable const* fromSlots(uintptr_t vt) noexcept {
        auto const* proxy = reinterpret_cast<ProxyPacketVtable const*>(vt - offsetof(ProxyPacketVtable, slots));
        return proxy->magic == ProxyPacketVtable::kMagic ? proxy : nullptr;
    }

    static RawResult proxyPacketReadWithCtx(void* pkt, void* robs, void const* ctx) {
        auto const* proxy = fromSlots(mc::stripTag(readField<uintptr_t>(pkt, 0)));
        if (proxy) writeField(pkt, 0, proxy->origVtable);

        auto&            runtime = AndroidGameRuntime::instance();
        DetourDepthGuard guard(runtime.mActiveDetours);
        auto const*      stream  = static_cast<McReadOnlyBinaryStream const*>(robs);
        size_t           begin   = 0;
        bool             capture = proxy && !runtime.mStopping.load(std::memory_order_acquire)
                    && runtime.mRecordingPacketsActive.load(std::memory_order_acquire) && isSanePtr(stream);
        if (capture) {
            begin   = stream->mReadPointer;
            capture = stream->mView.data() && begin <= stream->mView.size();
        }

        // Keep a single result object so the original reader constructs directly in the caller's x8 buffer.
        PacketReadWithCtxFn const origFn =
            proxy ? proxy->origReadWithCtxFn : +[](void*, void*, void const*) { return RawResult{}; };
        RawResult res      = origFn(pkt, robs, ctx);
        gReadPacket        = {};
        bool const decoded = proxy && (res.bytes[0x40] & 1u) != 0u;
        if (decoded && capture && !stream->mHasOverflowed && stream->mView.data() && stream->mReadPointer >= begin
            && stream->mReadPointer <= stream->mView.size()) {
            size_t const len      = stream->mReadPointer - begin;
            gReadPacket.oversized = len > kMaxSerializedPacketBytes;
            if (!gReadPacket.oversized) gReadPacket.bytes.assign(stream->mView.data() + begin, len);
            gReadPacket.packet = pkt;
            gReadPacket.valid  = true;
        } else if (decoded) {
            // Recording can start between read and handle, after decoding consumed recipe state.
            gReadPacket.packet                = pkt;
            gReadPacket.decodedWithoutCapture = true;
        }
        return res;
    }
};

AndroidGameRuntime& AndroidGameRuntime::instance() {
    // Explicit shutdown owns teardown. Static destruction cannot veto member destruction
    // on a drain timeout, and outstanding packets can still reference the proxy registry.
    static auto& runtime = *new AndroidGameRuntime;
    return runtime;
}

AndroidGameRuntime::AndroidGameRuntime()
: mHookOwner(std::make_unique<HookOwner>()),
  mProxyRegistry(std::make_unique<ProxyRegistry>()) {}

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
    ports::logInfo(
        "AndroidGameRuntime: anchors ready (resolve_ms={:.2f} main_wait_ms={:.2f} prefetched={})",
        mAnchors.resolveMs,
        mainWaitMs,
        prefetched ? "true" : "false"
    );
    mDetourAnchors = mAnchors;
    mInitialized   = true;

    if (!mAnchors.mcpeFound) {
        ports::logWarn("AndroidGameRuntime: libminecraftpe.so not loaded; runtime hooks disabled");
        return false;
    }

    mMcNewFn.store(resolveMinecraftNewFn(), std::memory_order_release);
    mMcDeleteFn.store(resolveMinecraftDeleteFn(), std::memory_order_release);
    if (!mMcNewFn.load(std::memory_order_acquire) || !mMcDeleteFn.load(std::memory_order_acquire)) {
        ports::logWarn("AndroidGameRuntime: failed to resolve Minecraft operator new or delete");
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
            ports::logWarn("AndroidGameRuntime: failed to hook ClientInstance::update");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: ClientInstance::update anchor unresolved; update hook skipped");
    }

    if (isCodePtrInImage(mDetourAnchors.levelTickVa, mDetourAnchors)) {
        if (mHookOwner->levelTickHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.levelTickVa)),
                hookEntry<&levelTickDetour>(),
                &mOrigLevelTick,
                pl::memory::HookPriority::Normal
            )) {
            mLevelTickHooked.store(true, std::memory_order_release);
        } else {
            ports::logWarn("AndroidGameRuntime: failed to hook Level::tick");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: Level::tick anchor unresolved; tick hook skipped");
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
            ports::logWarn("AndroidGameRuntime: failed to hook LoopbackPacketSender::send");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: LoopbackPacketSender::send anchor unresolved; packet hook skipped");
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
            ports::logWarn("AndroidGameRuntime: failed to hook MinecraftScreenController::tick");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: MinecraftScreenController::tick anchor unresolved; mscTick hook skipped");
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
            ports::logWarn("AndroidGameRuntime: failed to hook StartMenuScreenController::tick");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: StartMenuScreenController::tick anchor unresolved; smscTick hook skipped");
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
            ports::logWarn("AndroidGameRuntime: failed to hook ServerLevel::_subTick");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: ServerLevel::_subTick anchor unresolved; serverSubTick hook skipped");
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
            ports::logWarn("AndroidGameRuntime: failed to hook MinecraftPackets::createPacket");
        }
    } else {
        ports::logWarn(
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
            ports::logWarn("AndroidGameRuntime: failed to hook OptionRegistry::getHideHud");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: OptionRegistry::getHideHud anchor unresolved; forceHideHud hook skipped");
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
            ports::logWarn("AndroidGameRuntime: failed to hook ScreenController::handleEvent");
        }
    } else {
        ports::logWarn(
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
            ports::logWarn("AndroidGameRuntime: failed to hook ScreenController::bind");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: ScreenController::bind anchor unresolved; native UI bind hook skipped");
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
            ports::logWarn("AndroidGameRuntime: failed to hook HudScreenController::tick");
        }
    } else {
        ports::logWarn("AndroidGameRuntime: HudScreenController::tick anchor unresolved; native HUD tick hook skipped");
    }

    bool const setBoolReady     = isCodePtrInImage(mDetourAnchors.uiPropertyBagSetBoolVa, mDetourAnchors);
    bool const setStrReady      = isCodePtrInImage(mDetourAnchors.uiPropertyBagSetStringVa, mDetourAnchors);
    bool const leaveScreenReady = isCodePtrInImage(mDetourAnchors.msmLeaveScreenVa, mDetourAnchors);
    bool const nativeUiReady    = mScHandleEventHooked.load(std::memory_order_acquire)
                            && mScBindHooked.load(std::memory_order_acquire) && setBoolReady && setStrReady;
    mNativeUiHooked.store(nativeUiReady, std::memory_order_release);
    ports::logInfo(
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
        ports::logWarn(
            "AndroidGameRuntime: LocalPlayer::applyTurnDelta anchor unresolved; using ActorRotationComponent fallback"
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
        ports::logInfo(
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
        ports::logInfo("AndroidGameRuntime: hooked LevelRendererPlayer::getFov");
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
        ports::logInfo("AndroidGameRuntime: hooked Dimension::getTimeOfDay");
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
        ports::logInfo("AndroidGameRuntime: hooked LevelRendererPlayer::tickRain");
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
        ports::logInfo(
            "AndroidGameRuntime: hooked TheEndDimension::tick (dragonFightOff={})",
            mDetourAnchors.theEndDimensionDragonFightOff
        );
    }

    if (mDetourAnchors.ssfLoadFromMemoryVa) {
        installDetour(
            mDetourAnchors.ssfLoadFromMemoryVa,
            mDetourAnchors,
            hookEntry<&ssfLoadFromMemoryDetour>(),
            mOrigSsfLoadFromMemory,
            mHookOwner->ssfLoadFromMemoryHook,
            mSsfLoadFromMemoryHooked,
            "SoundSystemFMOD::loadFromMemory"
        );
    }
    mHasWorldLaunchHooks.store(mAnchors.hasWorldLaunchHooks(), std::memory_order_release);
    mHasPacketReplayHooks.store(mAnchors.hasPacketReplayHooks(), std::memory_order_release);
#else
    ports::logWarn("AndroidGameRuntime: preloader hook backend unavailable in this build");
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
            ports::logWarn("AndroidGameRuntime: restoring export throttling during teardown without a client update");
            if (!restore()) ports::logWarn("AndroidGameRuntime: export throttling restore lost its live client");
        }
    }
    {
        std::queue<GameTask> discarded;
        {
            // Keep the sync gate live for retries, and exclude replacement mounts until stopping is published.
            std::unique_lock packs(mResourcePackMutex, std::try_to_lock);
            if (!packs || !unmountReplayResourcePacksLocked()) {
                ports::logWarn("AndroidGameRuntime: replay pack removal unconfirmed; retaining runtime for retry");
                return false;
            }
            std::scoped_lock lock(mBgfxResizeMutex, mTaskMutex);
            if (hasPendingExportViewportRestore()) {
                ports::logWarn("AndroidGameRuntime: viewport restore pending; retaining runtime for retry");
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
        mLrpGetFovHooked.store(false, std::memory_order_release);
        mDimensionGetTimeOfDayHooked.store(false, std::memory_order_release);
        mLrpTickRainHooked.store(false, std::memory_order_release);
        mTheEndDimensionTickHooked.store(false, std::memory_order_release);
        mSsfLoadFromMemoryHooked.store(false, std::memory_order_release);
        mNativeUiHooked.store(false, std::memory_order_release);
        mHasWorldLaunchHooks.store(false, std::memory_order_release);
        mHasPacketReplayHooks.store(false, std::memory_order_release);
        mNameTagHooked.store(false, std::memory_order_release);
        mBgfxGlContextResizeHooked.store(false, std::memory_order_release);
        mBgfxResizeHooked.store(false, std::memory_order_release);
    }
    if (!mHookOwner->tryUnhook()) {
        ports::logError("AndroidGameRuntime: trampoline drain or unhook failed; retaining hooks for retry");
        return false;
    }
    if (!waitForActiveDetours()) {
        ports::logError("AndroidGameRuntime: detour drain timed out; retaining runtime state for shutdown retry");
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
    setSeekFreezeCallbacks({}, {});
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
        mTickCallback = {};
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
            mLocalDimensionId.store(-1, std::memory_order_release);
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

void AndroidGameRuntime::setMemorySoundRecordCallback(MemorySoundRecordCallback cb) {
    std::lock_guard lock(mMemorySoundRecordMutex);
    mMemorySoundRecordCallback.swap(cb);
}

void AndroidGameRuntime::setPacketRecordCallback(PacketRecordCallback cb) {
    std::lock_guard lock(mPacketRecordCallbackMutex);
    mPacketRecordCallback = std::move(cb);
}

void AndroidGameRuntime::setWorldExitCallback(WorldExitCallback cb) {
    std::lock_guard lock(mWorldExitCallbackMutex);
    mWorldExitCallback = std::move(cb);
}

void AndroidGameRuntime::setWorldEntitiesProvider(WorldEntitiesProvider provider) {
    std::lock_guard lock(mWorldEntitiesProviderMutex);
    mWorldEntitiesProvider = std::move(provider);
}

void AndroidGameRuntime::setRecordingPacketsActive(bool active) {
    mRecordingPacketsActive.store(active, std::memory_order_release);
}

void AndroidGameRuntime::setReplayIsolation(bool active, bool worldJoined, bool suppressServerSubTick) {
    bool const wasActive = mReplayIsolationActive.load(std::memory_order_acquire);
    if (!active) {
        mReplayIsolationActive.store(false, std::memory_order_release);
        mReplayWorldJoined.store(false, std::memory_order_release);
        mSuppressServerSubTick.store(false, std::memory_order_release);
        mSubChunkRequestCount.store(0u, std::memory_order_release);
        mDroppedLocalFullChunkCount.store(0u, std::memory_order_release);
        mLoggedFirstInjectFullChunk.store(false, std::memory_order_release);
        mLoggedFirstInjectSubChunk.store(false, std::memory_order_release);
        mLoggedFirstSubChunkReqBytes.store(false, std::memory_order_release);
        {
            std::lock_guard lock(mPendingSubChunkRequestsMutex);
            mPendingSubChunkRequests.clear();
        }
        return;
    }
    if (!wasActive) {
        mSubChunkRequestCount.store(0u, std::memory_order_release);
        mDroppedLocalFullChunkCount.store(0u, std::memory_order_release);
        mLoggedFirstInjectFullChunk.store(false, std::memory_order_release);
        mLoggedFirstInjectSubChunk.store(false, std::memory_order_release);
        mLoggedFirstSubChunkReqBytes.store(false, std::memory_order_release);
        {
            std::lock_guard lock(mPendingSubChunkRequestsMutex);
            mPendingSubChunkRequests.clear();
        }
    }
    mReplayWorldJoined.store(worldJoined, std::memory_order_release);
    mSuppressServerSubTick.store(suppressServerSubTick, std::memory_order_release);
    mReplayIsolationActive.store(true, std::memory_order_release);
}

std::vector<std::string> AndroidGameRuntime::takePendingSubChunkRequests() {
    std::vector<std::string> out;
    std::lock_guard          lock(mPendingSubChunkRequestsMutex);
    out.swap(mPendingSubChunkRequests);
    return out;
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
    out.fmodNrtHooked               = mFmodNrtHooked.load(std::memory_order_acquire);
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

bool AndroidGameRuntime::canLaunchReplayWorld() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mUpdateHooked.load(std::memory_order_acquire)
        && mHasWorldLaunchHooks.load(std::memory_order_acquire)
        && isSanePtr(mClientInstance.load(std::memory_order_acquire))
        && isSanePtr(mScreenModel.load(std::memory_order_acquire));
}

bool AndroidGameRuntime::isInServer() const noexcept { return mInServer.load(std::memory_order_acquire); }

bool AndroidGameRuntime::canChangeDimension() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mDetourAnchors.hasDimensionTeleportHooks()
        && mServerSubTickHooked.load(std::memory_order_acquire) && mDetourAnchors.hasDimensionAckHooks()
        && mLoopbackSendHooked.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isLeaveGameDone() const noexcept { return mIsLeaveGameDone.load(std::memory_order_acquire); }

bool AndroidGameRuntime::isPacketCaptureReady() const noexcept {
    return mHasPacketReplayHooks.load(std::memory_order_acquire) && mCreatePacketHooked.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isPacketReplayReady() const noexcept {
    return isPacketCaptureReady() && isSanePtr(mClientNetworkHandler.load(std::memory_order_acquire))
        && mHasServerNetId.load(std::memory_order_acquire);
}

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

bool AndroidGameRuntime::isPacketCodecReady() const noexcept {
    auto const& a = mDetourAnchors;
    return !mStopping.load(std::memory_order_acquire) && a.packets.hasAllPacketLayouts()
        && isSaneAddr(a.vtableBinaryStream) && isSaneAddr(a.vtableReadOnlyBinaryStream) && a.packetGetIdSlot >= 0
        && a.packetReadSlot >= 0 && a.packetWriteSlot >= 0
        && (loadOrigPtr(mOrigCreatePacket) != nullptr || isCodePtrInImage(a.mcPacketsCreatePacketVa, a));
}

AndroidGameRuntime::RawSharedPtr AndroidGameRuntime::createNativePacket(uint16_t packetId) const noexcept {
    TrampolineLease lease;
    if (mStopping.load(std::memory_order_acquire)) return {};
    auto const& a      = mDetourAnchors;
    auto        create = reinterpret_cast<CreatePacketFn>(loadOrigPtr(mOrigCreatePacket));
    if (!create) {
        if (!isCodePtrInImage(a.mcPacketsCreatePacketVa, a)) return {};
        create = reinterpret_cast<CreatePacketFn>(mc::stripTag(a.mcPacketsCreatePacketVa));
    }
    auto sp = create(static_cast<int>(packetId));
    if (getPacketId(sp.ptr, a) != static_cast<int>(packetId)) {
        releaseMcSharedPtr(sp);
        return {};
    }
    return sp;
}

void AndroidGameRuntime::releaseNativeSharedPtr(RawSharedPtr& sp) noexcept { releaseMcSharedPtr(sp); }

namespace {
// AAPCS64 passes the result storage in x8. Weak ownership is released explicitly via MC.
struct McWeakPtrSret {
    void* ptr{nullptr};
    void* ctrl{nullptr};
    ~McWeakPtrSret() noexcept {}
};
static_assert(sizeof(McWeakPtrSret) == 16 && !std::is_trivially_destructible_v<McWeakPtrSret>);

bool isLiveItemRegistry(void* ptr, void* ctrl) noexcept {
    if (!isSanePtr(ptr) || !isSanePtr(ctrl)) return false;
    // libc++ stores the strong count minus one after the control block's vptr.
    auto const* owners = reinterpret_cast<int64_t const*>(static_cast<uint8_t*>(ctrl) + 8);
    return __atomic_load_n(owners, __ATOMIC_ACQUIRE) >= 0;
}

void releaseRegistryWeak(void* ctrl, uintptr_t releaseVa) noexcept {
    if (isSanePtr(ctrl)) reinterpret_cast<void (*)(void*)>(mc::stripTag(releaseVa))(ctrl);
}
} // namespace

void AndroidGameRuntime::captureItemRegistryOnGameThread() noexcept {
    auto const& a = mDetourAnchors;
    if (!a.hasItemRegistryScopeAnchors()) return;
    auto const weak       = reinterpret_cast<McWeakPtrSret (*)()>(mc::stripTag(a.itemRegistryGetVa))();
    void*      release    = weak.ctrl;
    bool       logCapture = false;
    if (isLiveItemRegistry(weak.ptr, weak.ctrl)) {
        std::lock_guard lock(mItemRegistryMutex);
        if (!mStopping.load(std::memory_order_acquire)) {
            auto& current = mCapturedItemRegistry;
            if (current.ptr != weak.ptr || current.ctrl != weak.ctrl) {
                release = current.ctrl;
                current = {weak.ptr, weak.ctrl};
            }
            logCapture = !mLoggedItemRegistryCapture.exchange(true, std::memory_order_relaxed);
        }
    }
    releaseRegistryWeak(release, a.weakPtrReleaseWeakVa);
    if (logCapture) ports::logInfo("AndroidGameRuntime: captured ItemRegistry on game thread");
}

void AndroidGameRuntime::releaseCapturedItemRegistry() noexcept {
    RawWeakPtr old;
    {
        std::lock_guard lock(mItemRegistryMutex);
        old = std::exchange(mCapturedItemRegistry, RawWeakPtr{});
    }
    releaseRegistryWeak(old.ctrl, mDetourAnchors.weakPtrReleaseWeakVa);
}

class AndroidGameRuntime::ScopedCapturedItemRegistry {
public:
    explicit ScopedCapturedItemRegistry(AndroidGameRuntime const& runtime) noexcept {
        if (runtime.isOnGameThread() && runtime.mInGameUpdate.load(std::memory_order_acquire)) return;
        std::lock_guard lock(runtime.mItemRegistryMutex);
        auto const&     weak = runtime.mCapturedItemRegistry;
        if (!isLiveItemRegistry(weak.ptr, weak.ctrl)) return;
        auto const& a = runtime.mDetourAnchors;
        using Ctor    = void (*)(void*, RawWeakPtr const*);
        reinterpret_cast<Ctor>(mc::stripTag(a.scopedItemRegistryCtorVa))(mScopeBuf, &weak);
        mDtor = reinterpret_cast<void (*)(void*)>(mc::stripTag(a.scopedItemRegistryDtorVa));
    }
    ScopedCapturedItemRegistry(ScopedCapturedItemRegistry const&)            = delete;
    ScopedCapturedItemRegistry& operator=(ScopedCapturedItemRegistry const&) = delete;
    ~ScopedCapturedItemRegistry() noexcept {
        if (mDtor) mDtor(mScopeBuf);
    }

private:
    alignas(8) uint8_t mScopeBuf[0x18]{};
    void (*mDtor)(void*){nullptr};
};

bool AndroidGameRuntime::readNativePacket(void* pkt, std::string_view payload) const noexcept {
    ScopedCapturedItemRegistry registry(*this);
    auto const&                a = mDetourAnchors;
    if (mStopping.load(std::memory_order_acquire) || !isSaneAddr(a.vtableReadOnlyBinaryStream)) return false;
    auto const readFnVa = resolveInstanceVtableFn(pkt, a.packetReadSlot, 0, a);
    if (!readFnVa) return false;
    McReadOnlyBinaryStream robs{};
    robs.vptr           = mc::stripTag(a.vtableReadOnlyBinaryStream);
    robs.mView          = payload.empty() ? std::string_view("", 0) : payload;
    RawResult const res = reinterpret_cast<PacketReadFn>(readFnVa)(pkt, &robs);
    return ((res.bytes[0x40] & 1u) != 0u) && !robs.mHasOverflowed && robs.mReadPointer == payload.size();
}

std::string AndroidGameRuntime::writeNativePacket(void const* pkt) const {
    ScopedCapturedItemRegistry registry(*this);
    return serializePacket(pkt, mDetourAnchors, mMcDeleteFn.load(std::memory_order_acquire));
}

void* AndroidGameRuntime::mcNewFn() const noexcept { return mMcNewFn.load(std::memory_order_acquire); }
void* AndroidGameRuntime::mcDeleteFn() const noexcept { return mMcDeleteFn.load(std::memory_order_acquire); }

bool AndroidGameRuntime::injectPacketOnGameThread(uint16_t packetId, std::string_view payload) {
    TrampolineLease lease;
    if (mStopping.load(std::memory_order_acquire) || !isPacketReplayReady()) {
        return false;
    }

    auto origCreatePacket = reinterpret_cast<CreatePacketFn>(loadOrigPtr(mOrigCreatePacket));
    if (!origCreatePacket) {
        return false;
    }

    void*                                        clientNetHandler = nullptr;
    std::array<uint8_t, kNetworkIdentifierBytes> netIdBuf{};
    {
        std::lock_guard lock(mNetCaptureMutex);
        if (!mHasServerNetId.load(std::memory_order_acquire)) {
            return false;
        }
        clientNetHandler = mClientNetworkHandler.load(std::memory_order_acquire);
        if (!isSanePtr(clientNetHandler)) {
            return false;
        }
        netIdBuf = mCapturedServerNetId;
    }

    AndroidGameAnchors const& a = mDetourAnchors;
    if (a.packetHandlerOff < 0 || a.packetReadSlot < 0 || a.dispatcherHandleSlot < 0
        || !isSaneAddr(a.vtableReadOnlyBinaryStream)) {
        return false;
    }

    ScopedMcSharedPtr pktGuard(origCreatePacket(static_cast<int>(packetId)));
    void*             pkt = pktGuard.sp.ptr;
    if (!isSanePtr(pkt)) {
        return false;
    }

    void const* origHandler = readField<void const*>(pkt, a.packetHandlerOff);
    if (!isSanePtr(origHandler)) {
        return false;
    }
    if (readField<void const*>(origHandler, 0) == static_cast<void const*>(kProxyDispatcherVtable)) {
        auto const* proxy = static_cast<ProxyDispatcher const*>(origHandler);
        origHandler       = proxy->origHandler;
        writeField<void const*>(pkt, a.packetHandlerOff, origHandler);
        if (!isSanePtr(origHandler)) {
            return false;
        }
    }

    uintptr_t const pktVt = readField<uintptr_t>(pkt, 0);
    if (!isSaneAddr(pktVt)) {
        return false;
    }
    uintptr_t const readFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(pktVt)), a.packetReadSlot * 8);
    if (!isCodePtrInImage(readFnVa, a)) {
        return false;
    }

    uintptr_t const handlerVt = readField<uintptr_t>(origHandler, 0);
    if (!isSaneAddr(handlerVt)) {
        return false;
    }
    uintptr_t const handleFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(handlerVt)), a.dispatcherHandleSlot * 8);
    if (!isCodePtrInImage(handleFnVa, a)) {
        return false;
    }

    McReadOnlyBinaryStream robs{};
    robs.vptr           = mc::stripTag(a.vtableReadOnlyBinaryStream);
    robs.mView          = payload.empty() ? std::string_view("", 0) : payload;
    robs.mReadPointer   = 0;
    robs.mHasOverflowed = false;

    RawResult const res      = reinterpret_cast<PacketReadFn>(mc::stripTag(readFnVa))(pkt, &robs);
    bool const readOk   = ((res.bytes[0x40] & 1u) != 0u) && !robs.mHasOverflowed && robs.mReadPointer == payload.size();
    if (packetId == core::protocol::PacketIds::FullChunkData
        && !mLoggedFirstInjectFullChunk.exchange(true, std::memory_order_acq_rel)) {
        if (auto* host = ports::tryPlatformHost()) {
            host->log(
                ports::LogLevel::Info,
                "AndroidGameRuntime: first inject FullChunkData id=" + std::to_string(packetId) + " payload="
                    + std::to_string(payload.size()) + " readOk=" + (readOk ? "true" : "false") + " readPtr="
                    + std::to_string(robs.mReadPointer) + " overflow=" + (robs.mHasOverflowed ? "true" : "false")
            );
        }
    } else if (packetId == core::protocol::PacketIds::SubChunkPacket
               && !mLoggedFirstInjectSubChunk.exchange(true, std::memory_order_acq_rel)) {
        if (auto* host = ports::tryPlatformHost()) {
            host->log(
                ports::LogLevel::Info,
                "AndroidGameRuntime: first inject SubChunkPacket id=" + std::to_string(packetId) + " payload="
                    + std::to_string(payload.size()) + " readOk=" + (readOk ? "true" : "false") + " readPtr="
                    + std::to_string(robs.mReadPointer) + " overflow=" + (robs.mHasOverflowed ? "true" : "false")
            );
        }
    }
    if (!readOk) {
        uint64_t const failCount = mInjectReadFailCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (failCount <= 8u || (failCount % 100u) == 0u) {
            if (auto* host = ports::tryPlatformHost()) {
                host->log(
                    ports::LogLevel::Warn,
                    "AndroidGameRuntime: injectPacket read failed id=" + std::to_string(packetId)
                        + " bytes=" + std::to_string(payload.size()) + " readPtr=" + std::to_string(robs.mReadPointer)
                        + " overflow=" + (robs.mHasOverflowed ? "true" : "false")
                        + " count=" + std::to_string(failCount)
                );
            }
        }
        return false;
    }

    ScopedAtomicPtr injectingGuard(mInjectingPacket, pkt);
    reinterpret_cast<DispatcherHandleFn>(mc::stripTag(handleFnVa))(
        origHandler,
        netIdBuf.data(),
        clientNetHandler,
        &pktGuard.sp
    );
    return true;
}

bool AndroidGameRuntime::injectPacket(uint16_t packetId, std::string_view payload) {
    if (mStopping.load(std::memory_order_acquire) || !isPacketReplayReady()) {
        return false;
    }
    if (std::this_thread::get_id() == mGameThreadId.load(std::memory_order_acquire)
        && mInClientInstanceUpdate.load(std::memory_order_acquire)) {
        return injectPacketOnGameThread(packetId, payload);
    }
    if (!mUpdateHooked.load(std::memory_order_acquire)) {
        return false;
    }
    enqueueGameTask([this, packetId, copy = std::string(payload)](void*) {
        (void)injectPacketOnGameThread(packetId, copy);
    });
    return true;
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

namespace {

bool isReplayCycleRule(std::string_view name) noexcept {
    auto matches = [name](std::string_view lower) {
        return std::equal(name.begin(), name.end(), lower.begin(), lower.end(), [](char ch, char expected) {
            return (ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch) == expected;
        });
    };
    return matches("dodaylightcycle") || matches("doweathercycle");
}

template <size_t N>
bool configureReplaySettings(
    uint8_t (&settingsBuf)[N],
    AndroidGameAnchors const&            a,
    core::replay::ReplayWorldSpec const& spec
) noexcept {
    auto const& p   = a.packets;
    auto        put = [&](int32_t off, auto const& value) {
        if (off < 0 || static_cast<size_t>(off) + sizeof(value) > sizeof(settingsBuf)) return false;
        writeField(settingsBuf, off, value);
        return true;
    };
    int32_t const spawn[3]{spec.spawnX, spec.spawnY, spec.spawnZ};
    if (!put(p.levelSettingsSeedOff, spec.randomSeed) || !put(p.levelSettingsGameTypeOff, int32_t{6}) // Spectator
        || !put(p.levelSettingsForceGameTypeOff, uint8_t{1})
        || !put(p.levelSettingsGeneratorOff, int32_t{spec.useVoidGenerator ? 5 : 2}) // Void or Flat
        || !put(p.levelSettingsDayCycleStopTimeOff, static_cast<int32_t>(spec.timeOfDay))
        || !put(p.levelSettingsImmutableWorldOff, uint8_t{1}) || !put(p.levelSettingsMultiplayerIntentOff, uint8_t{0})
        || !put(p.levelSettingsLanBroadcastIntentOff, uint8_t{0})
        || !put(p.levelSettingsDaylightCycleOff, uint8_t{2}) // LockTime
        || !put(p.levelSettingsDisablePlayerInteractionsOff, uint8_t{1})
        || !put(p.levelSettingsDefaultSpawnOff, spawn)) {
        return false;
    }

    if (p.levelSettingsGameRulesOff < 0 || p.gameRulesVecOff < 0 || p.gameRuleStride <= 0
        || static_cast<size_t>(p.levelSettingsGameRulesOff) + p.gameRulesVecOff + 2 * sizeof(uintptr_t)
               > sizeof(settingsBuf)) {
        return false;
    }
    auto* const gameRulesPtr = settingsBuf + p.levelSettingsGameRulesOff;
    auto* const vec          = gameRulesPtr + p.gameRulesVecOff;
    auto const  begin        = readField<uintptr_t>(vec, 0);
    auto const  end          = readField<uintptr_t>(vec, sizeof(uintptr_t));
    auto const  stride       = static_cast<size_t>(p.gameRuleStride);
    auto fits = [stride](int32_t off, size_t size) { return off >= 0 && static_cast<size_t>(off) + size <= stride; };
    if (!isSaneAddr(begin) || end < begin || (end - begin) % stride != 0 || (end - begin) / stride > 256
        || !fits(p.gameRuleNameOff, sizeof(McLibcxxString)) || !fits(p.gameRuleTypeOff, sizeof(uint8_t))
        || !fits(p.gameRuleValueOff, sizeof(uint8_t)) || !fits(p.gameRuleEnabledOff, sizeof(uint8_t))) {
        return false;
    }
    for (auto addr = begin; addr < end; addr += stride) {
        auto* rule = reinterpret_cast<uint8_t*>(addr);
        if (readField<uint8_t>(rule, p.gameRuleTypeOff) != 1
            || !isReplayCycleRule(viewMcLibcxxString(rule + p.gameRuleNameOff))) {
            continue;
        }
        writeField(rule, p.gameRuleValueOff, uint8_t{0});
        writeField(rule, p.gameRuleEnabledOff, uint8_t{1});
    }
    return true;
}

} // namespace

void AndroidGameRuntime::launchReplayWorldAsync(
    std::string                   levelId,
    core::replay::ReplayWorldSpec spec,
    LaunchWorldCallback           onResult
) {
    uint64_t const gen = ++mLaunchGeneration;
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)) {
        if (onResult) {
            onResult(false, "Runtime update hook unavailable");
        }
        return;
    }

    auto launch = [this, gen, levelId = std::move(levelId), spec = std::move(spec), onResult = std::move(onResult)](
                      void* ci
                  ) mutable {
        auto finish = [&](bool ok, std::string error) {
            if (onResult) {
                onResult(ok, std::move(error));
            }
        };

        if (mLaunchGeneration.load(std::memory_order_acquire) != gen) {
            finish(false, "launch cancelled");
            return;
        }
        if (!isSanePtr(ci)) {
            finish(false, "ClientInstance unavailable");
            return;
        }

        AndroidGameAnchors const& a = mDetourAnchors;

        bool inGameNow = mInWorld.load(std::memory_order_acquire);
        if (isCodePtrInImage(a.ciIsInGameVa, a)) {
            inGameNow = reinterpret_cast<CiBoolFn>(mc::stripTag(a.ciIsInGameVa))(ci);
        }
        void* mg          = getMinecraftGamePtr(ci, a);
        bool  inServerNow = mInServer.load(std::memory_order_acquire);
        if (isSanePtr(mg)) {
            inServerNow = isAnyServerActive(mg, a);
        }
        if (inGameNow || inServerNow) {
            finish(false, "Cannot launch while in world/server");
            return;
        }

        void* msm = mScreenModel.load(std::memory_order_acquire);
        if (!isSanePtr(msm) || !a.hasWorldLaunchHooks() || !isCodePtrInImage(a.msmStartLocalServerAsyncVa, a)
            || !isCodePtrInImage(a.levelSettingsDefaultCtorVa, a) || !isCodePtrInImage(a.levelSettingsDtorVa, a)) {
            finish(false, "World launch anchors or ScreenModel unavailable");
            return;
        }

        std::string sanitizedName;
        sanitizedName.reserve(22);
        for (unsigned char ch : spec.levelName) {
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
            bytes[0]    = static_cast<uint8_t>(sanitizedName.size() << 1u);
            std::memcpy(bytes + 1, sanitizedName.data(), sanitizedName.size());
            bytes[1u + sanitizedName.size()] = '\0';
        }

        alignas(16) uint8_t settingsBuf[0x800]{};
        using CtorDtorFn = void (*)(void*);
        reinterpret_cast<CtorDtorFn>(mc::stripTag(a.levelSettingsDefaultCtorVa))(settingsBuf);
        if (!configureReplaySettings(settingsBuf, a, spec)) {
            reinterpret_cast<CtorDtorFn>(mc::stripTag(a.levelSettingsDtorVa))(settingsBuf);
            finish(false, "Invalid LevelSettings layout or GameRules vector");
            return;
        }

        using MsmStartLocalServerFn =
            void (*)(void* msm, std::string const* levelId, McLibcxxString* levelNameInOut, void const* levelSettings);
        if (mLaunchGeneration.load(std::memory_order_acquire) != gen) {
            reinterpret_cast<CtorDtorFn>(mc::stripTag(a.levelSettingsDtorVa))(settingsBuf);
            finish(false, "launch cancelled");
            return;
        }
        reinterpret_cast<MsmStartLocalServerFn>(mc::stripTag(a.msmStartLocalServerAsyncVa))(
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

        reinterpret_cast<CtorDtorFn>(mc::stripTag(a.levelSettingsDtorVa))(settingsBuf);

        if (auto* host = ports::tryPlatformHost()) {
            host->log(
                ports::LogLevel::Info,
                "AndroidGameRuntime: launched replay world id=" + levelId + " name=" + sanitizedName
            );
        }
        finish(true, {});
    };
    enqueueGameTask(std::move(launch), /*notifyOnDiscard=*/true);
}

void AndroidGameRuntime::cancelPendingWorldLaunch() { ++mLaunchGeneration; }

void AndroidGameRuntime::requestLeaveGameAsync() {
    cancelPendingWorldLaunch();
    clearCapturedNetworkState();
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)) {
        return;
    }
    if (isCodePtrInImage(mDetourAnchors.ciRequestLeaveGameAsyncVa, mDetourAnchors)) {
        mIsLeaveGameDone.store(false, std::memory_order_release);
    }
    auto leave = [this](void* ci) {
        if (!isSanePtr(ci)) return;
        AndroidGameAnchors const& a = mDetourAnchors;
        if (!isCodePtrInImage(a.ciRequestLeaveGameAsyncVa, a)) return;
        reinterpret_cast<CiVoidFn>(mc::stripTag(a.ciRequestLeaveGameAsyncVa))(ci);
    };
    if (isOnGameThread()) leave(mClientInstance.load(std::memory_order_acquire));
    else enqueueGameTask(std::move(leave), false, true);
}

void AndroidGameRuntime::deleteWorldAsync(
    std::string                  levelId,
    std::filesystem::path        worldsRoot,
    std::function<void(bool ok)> onDone
) {
    struct DeleteCompletion {
        std::function<void(bool)> callback;
        void                      settle(bool ok) noexcept {
            auto cb = std::exchange(callback, {});
            try {
                if (cb) cb(ok);
            } catch (...) {
                // Completion ownership has already been consumed.
            }
        }
        ~DeleteCompletion() { settle(false); }
    };
    DeleteCompletion fallback{std::move(onDone)};
    auto             completion = std::make_shared<DeleteCompletion>();
    completion->callback        = std::exchange(fallback.callback, {});
    auto removeDirSafe          = [](std::string const& id, std::filesystem::path const& root) -> bool {
        if (id.empty() || id == "." || id == ".." || id.find('/') != std::string::npos
            || id.find('\\') != std::string::npos || root.empty()) {
            return false;
        }
        std::error_code ec;
        std::filesystem::remove_all(root / core::util::utf8ToPath(id), ec);
        return !ec;
    };

    enqueueGameTask([this,
                     levelId    = std::move(levelId),
                     worldsRoot = std::move(worldsRoot),
                     completion = std::move(completion),
                     removeDirSafe](void* ci) {
        AndroidGameAnchors const& a                  = mDetourAnchors;
        bool                      nativeDeleteCalled = false;
        if (!isSanePtr(ci)) return;
        {
            void* mg = getMinecraftGamePtr(ci, a);
            if (isSanePtr(mg) && isAnyServerActive(mg, a)) {
                if (auto* host = ports::tryPlatformHost()) {
                    host->log(
                        ports::LogLevel::Warn,
                        "AndroidGameRuntime: skipped deleting replay world while server active id=" + levelId
                    );
                }
                completion->settle(false);
                return;
            }
            void* llc = getLevelListCachePtr(mg, a);
            if (isSanePtr(llc) && a.llcDeleteLevelSlot >= 0) {
                uintptr_t const llcVt = readField<uintptr_t>(llc, 0);
                if (isSaneAddr(llcVt)) {
                    uintptr_t const delFn = readField<uintptr_t>(
                        reinterpret_cast<void const*>(mc::stripTag(llcVt)),
                        a.llcDeleteLevelSlot * 8
                    );
                    if (isCodePtrInImage(delFn, a)) {
                        using LlcDeleteFn = void (*)(void*, std::string const*);
                        reinterpret_cast<LlcDeleteFn>(mc::stripTag(delFn))(llc, &levelId);
                        nativeDeleteCalled = true;
                    }
                }
            }
        }
        bool ok = false;
        if (nativeDeleteCalled) {
            std::error_code ec;
            bool const      stillExists = std::filesystem::exists(worldsRoot / core::util::utf8ToPath(levelId), ec);
            ok                          = !ec && (!stillExists || removeDirSafe(levelId, worldsRoot));
        } else {
            ok = removeDirSafe(levelId, worldsRoot);
        }
        if (auto* host = ports::tryPlatformHost()) {
            host->log(
                ports::LogLevel::Info,
                "AndroidGameRuntime: deleted replay world id=" + levelId + (ok ? " ok=true" : " ok=false")
            );
        }
        completion->settle(ok);
    });
}

AndroidLivePose AndroidGameRuntime::readLivePose() const noexcept {
    std::lock_guard lock(mPoseMutex);
    return mLivePose;
}

uint64_t AndroidGameRuntime::worldSessionId() const noexcept { return mWorldSessionId.load(std::memory_order_acquire); }

ports::ActiveWorldIdentity AndroidGameRuntime::activeWorldIdentity() const {
    std::lock_guard lock(mDimensionMutex);
    return {worldSessionId(), mObservedLevelId, mObservedWorldName, mInServer.load(std::memory_order_acquire)};
}

ports::LocalIdentitySnapshot AndroidGameRuntime::readLocalIdentity() const {
    std::lock_guard              lock(mDimensionMutex);
    ports::LocalIdentitySnapshot snapshot{};
    snapshot.worldSessionId = worldSessionId();
    if (!snapshot.worldSessionId || snapshot.worldSessionId != mLocalIdentityWorldSessionId) return snapshot;
    snapshot.playerAvailable = mLocalPlayerAvailable;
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

bool AndroidGameRuntime::hasEntity(int64_t uniqueId) const {
    if (!isOnGameThread() || mStopping.load()) return false;
    auto const& a  = mDetourAnchors;
    void* const ci = mClientInstance.load();
    if (!isSanePtr(ci) || !isCodePtrInImage(a.ciGetLevelVa, a) || !isCodePtrInImage(a.levelFetchEntityVa, a))
        return false;
    void* const level = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci);
    using FetchEntity = void* (*)(void*, int64_t, bool);
    return isSanePtr(level)
        && reinterpret_cast<FetchEntity>(mc::stripTag(a.levelFetchEntityVa))(level, uniqueId, false);
}

void* AndroidGameRuntime::localBlockSourceOnGameThread() const {
    auto const& a  = mDetourAnchors;
    void* const ci = mClientInstance.load();
    if (!isOnGameThread() || mStopping.load() || !isInWorld() || isDimensionTransitionScreenVisible() || !isSanePtr(ci)
        || !isCodePtrInImage(a.ciGetLocalPlayerVa, a))
        return nullptr;
    void* const player = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    if (!isSanePtr(player)) return nullptr;
    if (isCodePtrInImage(a.actorGetDimensionBlockSourceVa, a)) {
        void* const source = reinterpret_cast<CiPtrFn>(mc::stripTag(a.actorGetDimensionBlockSourceVa))(player);
        if (isSanePtr(source)) return source;
    }
    int32_t const id = readLocalDimensionId();
    if (id < 0 || !isCodePtrInImage(a.ciGetLevelVa, a) || !isCodePtrInImage(a.clientLevelGetDimensionVa, a)
        || !isCodePtrInImage(a.dimGetBlockSourceVa, a))
        return nullptr;
    void* const level = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci);
    if (!isSanePtr(level)) return nullptr;
    using DimensionLookup = RawSharedPtr (*)(void*, int32_t);
    auto const ref        = reinterpret_cast<DimensionLookup>(mc::stripTag(a.clientLevelGetDimensionVa))(level, id);
    if (!isSanePtr(ref.ptr)) return nullptr;
    return reinterpret_cast<CiPtrFn>(mc::stripTag(a.dimGetBlockSourceVa))(ref.ptr);
}

bool AndroidGameRuntime::hasBlockEntity(int32_t x, int32_t y, int32_t z) const {
    if (!isOnGameThread() || mStopping.load()) return false;
    auto const fn = mDetourAnchors.blockSourceGetBlockEntityVa;
    if (!isCodePtrInImage(fn, mDetourAnchors)) return false;
    void* const source = localBlockSourceOnGameThread();
    struct BlockPos {
        int32_t x, y, z;
    } const pos{x, y, z};
    using GetBlockEntity = void* (*)(void*, BlockPos const*);
    return isSanePtr(source) && reinterpret_cast<GetBlockEntity>(mc::stripTag(fn))(source, &pos);
}

bool AndroidGameRuntime::hasPersistentBlockHooks() const noexcept {
    auto const& a = mDetourAnchors;
    return !mStopping.load() && a.hasPersistentBlockHooks() && hasPersistentNbtHooks(a)
        && isValidVtable(a.vtableBlockSource, a) && isCodePtrInImage(a.ciGetLocalPlayerVa, a)
        && isCodePtrInImage(a.actorGetDimensionBlockSourceVa, a) && isCodePtrInImage(a.tryGetBlockFromNbtVa, a)
        && isCodePtrInImage(a.blockSourceSetBlockVa, a) && isCodePtrInImage(a.blockSourceSetExtraBlockVa, a);
}

bool AndroidGameRuntime::hasPersistentItemHooks() const noexcept {
    auto const& a = mDetourAnchors;
    return !mStopping.load() && a.hasPersistentItemHooks() && hasPersistentNbtHooks(a)
        && isValidVtable(a.vtableActor, a) && isValidVtable(a.vtableItemStack, a)
        && isValidVtable(a.vtableItemStackBase, a) && isCodePtrInImage(a.ciGetLevelVa, a)
        && isCodePtrInImage(a.levelFetchEntityVa, a) && isCodePtrInImage(a.levelGetRuntimeEntityVa, a)
        && isCodePtrInImage(a.itemStackBaseLoadVa, a) && isCodePtrInImage(a.itemStackFromTagVa, a)
        && isCodePtrInImage(a.itemStackDtorVa, a) && isCodePtrInImage(a.actorSetCarriedItemVa, a)
        && isCodePtrInImage(a.actorSetOffhandSlotVa, a) && isCodePtrInImage(a.actorSetArmorVa, a);
}

ports::PersistentBlockApplyResult
AndroidGameRuntime::applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& batch) {
    auto const count = static_cast<uint32_t>(batch.entries.size());
    if (!isOnGameThread() || !hasPersistentBlockHooks()) return {0, 0, 0, count};
    int32_t const dimension = readLocalDimensionId();
    if (dimension >= 0 && dimension != batch.dimensionId) return {0, count, 0, 0};
    void* const source = localBlockSourceOnGameThread();
    if (!isSanePtr(source)) return {0, 0, 0, count};

    struct BlockPos {
        int32_t x, y, z;
    };
    using TryGetBlock       = McTryGetBlockResult (*)(void const*, void*);
    using SetBlock          = bool (*)(void*, BlockPos const*, void const*, int, void*, void const*);
    using SetExtraBlock     = bool (*)(void*, BlockPos const*, void const*, int);
    auto const& a           = mDetourAnchors;
    auto const  tryGetBlock = reinterpret_cast<TryGetBlock>(mc::stripTag(a.tryGetBlockFromNbtVa));
    auto const  setBlock    = reinterpret_cast<SetBlock>(
        resolveInstanceVtableFn(source, a.blockSourceSetBlockSlot, a.blockSourceSetBlockVa, a)
    );
    auto const setExtraBlock = reinterpret_cast<SetExtraBlock>(
        resolveInstanceVtableFn(source, a.blockSourceSetExtraBlockSlot, a.blockSourceSetExtraBlockVa, a)
    );
    if (!setBlock || !setExtraBlock) return {0, 0, 0, count};

    // W4.9: structure change context, shared by all primary-layer writes in this batch.
    alignas(16) uint8_t changeCtx[0x40]{};
    constexpr uint32_t  structure = 0x37;
    std::memcpy(changeCtx + 0x20, &structure, sizeof(structure));
    changeCtx[0x24] = 1;

    uint32_t applied = 0;
    uint32_t dropped = 0;
    for (auto const& entry : batch.entries) {
        try {
            auto const tag = readPersistentTag(a, entry.blockNbt);
            if (!tag) {
                ++dropped;
                continue;
            }
            auto const result = tryGetBlock(tag.get(), nullptr);
            if (result.state != 2 || !result.block) {
                ++dropped;
                continue;
            }
            BlockPos const pos{entry.x, entry.y, entry.z};
            bool const     written = entry.layer == 0 ? setBlock(source, &pos, result.block, 3, nullptr, changeCtx)
                                                      : setExtraBlock(source, &pos, result.block, 3);
            if (written) ++applied;
            else ++dropped;
        } catch (...) {
            ++dropped;
        }
    }
    return {applied, 0, 0, dropped};
}

bool AndroidGameRuntime::applyPersistentItemUpdateOnGameThread(core::format::PersistentItemUpdateEntry const& entry) {
    if (!isOnGameThread() || !hasPersistentItemHooks()) return false;
    auto const& a  = mDetourAnchors;
    void* const ci = mClientInstance.load();
    if (!isSanePtr(ci)) return false;
    void* const level = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci);
    if (!isSanePtr(level)) return false;

    using core::protocol::kRecordedPlayerRuntimeId;
    using core::protocol::kRecordedPlayerUniqueId;
    using FetchEntity      = void* (*)(void*, int64_t, bool);
    using GetRuntimeEntity = void* (*)(void*, uint64_t, bool);
    bool const recorded =
        entry.actorUniqueId == kRecordedPlayerUniqueId || entry.actorRuntimeId == kRecordedPlayerRuntimeId;
    auto const uniqueId  = recorded ? kRecordedPlayerUniqueId : entry.actorUniqueId;
    auto const runtimeId = recorded ? kRecordedPlayerRuntimeId : entry.actorRuntimeId;
    void*      actor     = nullptr;
    if (uniqueId != 0) {
        auto const fn = resolveInstanceVtableFn(level, a.levelFetchEntitySlot, a.levelFetchEntityVa, a);
        if (fn) actor = reinterpret_cast<FetchEntity>(fn)(level, uniqueId, false);
    }
    if (!isSanePtr(actor) && runtimeId != 0) {
        auto const fn = resolveInstanceVtableFn(level, a.levelGetRuntimeEntitySlot, a.levelGetRuntimeEntityVa, a);
        if (fn) actor = reinterpret_cast<GetRuntimeEntity>(fn)(level, runtimeId, false);
    }
    if (!isSanePtr(actor)) return false;

    try {
        constexpr std::string_view emptyCompound{"\x0a\x00\x00\x00", 4};
        auto const tag = readPersistentTag(a, entry.wasNonEmpty ? std::string_view{entry.itemNbt} : emptyCompound);
        if (!tag) return false;

        using FromTag = McItemStackSret (*)(void const*);
        auto item     = reinterpret_cast<FromTag>(mc::stripTag(a.itemStackFromTagVa))(tag.get());
        // D1 destroys the game object but leaves the caller-owned sret storage in place.
        std::unique_ptr<void, McDestructor> const destroyItem{
            item.bytes,
            reinterpret_cast<McDestructor>(mc::stripTag(a.itemStackDtorVa))
        };
        if (entry.wasNonEmpty) {
            void const* itemPtr = nullptr;
            std::memcpy(&itemPtr, item.bytes + 0x08, sizeof(itemPtr));
            if (item.bytes[0x23] == 0 || (!itemPtr && item.bytes[0x22] == 0)) return false;
        }

        using Slot     = core::format::PersistentItemSlotKind;
        using SetHand  = void (*)(void*, void const*);
        using SetArmor = void (*)(void*, int, void const*);
        if (entry.slot == Slot::MainHand) {
            auto const fn = resolveInstanceVtableFn(actor, a.actorSetCarriedItemSlot, a.actorSetCarriedItemVa, a);
            if (!fn) return false;
            reinterpret_cast<SetHand>(fn)(actor, item.bytes);
        } else if (entry.slot == Slot::Offhand) {
            auto const fn = resolveInstanceVtableFn(actor, a.actorSetOffhandSlotSlot, a.actorSetOffhandSlotVa, a);
            if (!fn) return false;
            reinterpret_cast<SetHand>(fn)(actor, item.bytes);
        } else if (entry.slot >= Slot::ArmorHead && entry.slot <= Slot::ArmorBody) {
            int const  slot = static_cast<int>(entry.slot) - static_cast<int>(Slot::ArmorHead);
            auto const fn   = resolveInstanceVtableFn(actor, a.actorSetArmorSlot, a.actorSetArmorVa, a);
            if (!fn) return false;
            reinterpret_cast<SetArmor>(fn)(actor, slot, item.bytes);
        } else {
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool AndroidGameRuntime::hasBlockRaycastHooks() const noexcept {
    return !mStopping.load() && mDetourAnchors.hasBlockRaycastHooks();
}

std::optional<float> AndroidGameRuntime::clipDistanceOnGameThread(CameraRay const& ray) const {
    auto const& a = mDetourAnchors;
    if (!hasBlockRaycastHooks() || !isCodePtrInImage(a.blockSourceClipVa, a)
        || !isCodePtrInImage(a.hitResultWeakRefReleaseVa, a))
        return std::nullopt;
    void* const source = localBlockSourceOnGameThread();
    if (!isSanePtr(source)) return std::nullopt;

    float const            distance           = rayDistance(ray.anchor, ray.target);
    int const              maxDist            = static_cast<int>(std::ceil(distance)) + 1;
    constexpr int          collisionForCamera = 2;
    McLibcxxFunction const shouldCheckBlock{};
    auto const             clip    = reinterpret_cast<ClipFn>(mc::stripTag(a.blockSourceClipVa));
    auto const             castRay = [&](ports::RuntimeVec3 const& from,
                             ports::RuntimeVec3 const& to) -> std::optional<ports::RuntimeVec3> {
        auto const result =
            clip(source, from, to, false, collisionForCamera, maxDist, false, false, nullptr, shouldCheckBlock, false);
        // Even a miss can carry a weak control block.
        if (void* const weakCtrl = readField<void*>(result.hit, 0x40)) {
            reinterpret_cast<DeleteVoidFn>(mc::stripTag(a.hitResultWeakRefReleaseVa))(weakCtrl);
        }
        if (readField<uint32_t>(result.hit, 0x18) != 0) return std::nullopt;
        return readField<ports::RuntimeVec3>(result.hit, 0x2c);
    };
    return keyframe::clipCameraBoxDistance(ray.anchor, ray.target, keyframe::CameraWallMargin, castRay);
}

void AndroidGameRuntime::processPendingCameraRay() {
    std::optional<CameraRay> ray;
    {
        std::lock_guard lock(mRayMutex);
        if (!isInWorld() || isDimensionTransitionScreenVisible()) {
            mPendingRay.reset();
            mCachedClipDistance.reset();
            return;
        }
        ray.swap(mPendingRay);
    }
    if (!ray) return;
    auto const      clipped = clipDistanceOnGameThread(*ray);
    std::lock_guard lock(mRayMutex);
    mCachedRay          = *ray;
    mCachedClipDistance = clipped;
    mCachedRayTime      = std::chrono::steady_clock::now();
}

std::optional<ports::RuntimeVec3>
AndroidGameRuntime::clipCameraRay(ports::RuntimeVec3 anchor, ports::RuntimeVec3 target) const {
    if (!hasBlockRaycastHooks()) return std::nullopt;
    float const distance = rayDistance(anchor, target);
    if (!std::isfinite(distance) || distance <= 1e-4f || distance >= static_cast<float>(std::numeric_limits<int>::max())
        || !isInWorld() || isDimensionTransitionScreenVisible())
        return target;
    CameraRay const      ray{anchor, target};
    std::optional<float> clipped;
    if (isOnGameThread()) {
        clipped = clipDistanceOnGameThread(ray);
    } else {
        // EGL/bgfx may be holding up the client. Only exchange snapshots here, never wait for a tick.
        std::lock_guard lock(mRayMutex);
        mPendingRay = ray;
        if (mCachedClipDistance && std::chrono::steady_clock::now() - mCachedRayTime <= std::chrono::milliseconds(200)
            && rayDistance(anchor, mCachedRay.anchor) <= 0.25f && rayDistance(target, mCachedRay.target) <= 0.5f) {
            clipped = mCachedClipDistance;
        }
    }
    return keyframe::clippedCameraPosition(anchor, target, distance, clipped);
}

std::optional<std::array<int, 3>> AndroidGameRuntime::pickBlockOnGameThread(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) const {
    auto const& a = mDetourAnchors;
    if (!hasBlockRaycastHooks() || !isCodePtrInImage(a.blockSourceClipVa, a)
        || !isCodePtrInImage(a.hitResultWeakRefReleaseVa, a)) {
        return std::nullopt;
    }
    if (!isInWorld() || isDimensionTransitionScreenVisible()) {
        return std::nullopt;
    }
    if (!std::isfinite(origin[0]) || !std::isfinite(origin[1]) || !std::isfinite(origin[2])
        || !std::isfinite(direction[0]) || !std::isfinite(direction[1]) || !std::isfinite(direction[2])
        || !std::isfinite(maxDistance) || maxDistance <= 0.0f) {
        return std::nullopt;
    }
    float const dirLenSq = direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2];
    float const dirLen   = std::sqrt(dirLenSq);
    if (!std::isfinite(dirLen) || dirLen <= 1e-5f) {
        return std::nullopt;
    }

    void* const source = localBlockSourceOnGameThread();
    if (!isSanePtr(source)) {
        return std::nullopt;
    }

    float const            invLen            = 1.0f / dirLen;
    float const            ux                = direction[0] * invLen;
    float const            uy                = direction[1] * invLen;
    float const            uz                = direction[2] * invLen;
    constexpr float        kSegmentLength    = 16.0f;
    constexpr int          kShapeTypeOutline = 0;
    constexpr int          kSegmentMaxDist   = 17;
    McLibcxxFunction const shouldCheckBlock{};
    auto const             clipFn = reinterpret_cast<ClipFn>(mc::stripTag(a.blockSourceClipVa));

    for (float traveled = 0.0f; traveled < maxDistance; traveled += kSegmentLength) {
        float const segEnd = std::min(traveled + kSegmentLength, maxDistance);
        if (segEnd - traveled <= 1e-5f) {
            break;
        }
        ports::RuntimeVec3 const segStart{
            origin[0] + ux * traveled,
            origin[1] + uy * traveled,
            origin[2] + uz * traveled,
        };
        ports::RuntimeVec3 const segTarget{
            origin[0] + ux * segEnd,
            origin[1] + uy * segEnd,
            origin[2] + uz * segEnd,
        };
        auto const result = clipFn(
            source,
            segStart,
            segTarget,
            false,
            kShapeTypeOutline,
            kSegmentMaxDist,
            false,
            false,
            nullptr,
            shouldCheckBlock,
            false
        );
        if (void* const weakCtrl = readField<void*>(result.hit, 0x40)) {
            reinterpret_cast<DeleteVoidFn>(mc::stripTag(a.hitResultWeakRefReleaseVa))(weakCtrl);
        }
        if (readField<uint32_t>(result.hit, 0x18) == 0) {
            return std::array<int, 3>{
                readField<int32_t>(result.hit, 0x20),
                readField<int32_t>(result.hit, 0x24),
                readField<int32_t>(result.hit, 0x28),
            };
        }
    }
    return std::nullopt;
}

std::optional<std::array<int, 3>> AndroidGameRuntime::pickBlock(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) const {
    if (!isOnGameThread()) {
        return std::nullopt;
    }
    return pickBlockOnGameThread(origin, direction, maxDistance);
}

uint64_t AndroidGameRuntime::requestBlockPick(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) {
    if (!hasBlockRaycastHooks()) {
        return 0;
    }
    std::lock_guard lock(mBlockPickMutex);
    uint64_t const  token = mNextBlockPickToken++;
    if (mNextBlockPickToken == 0) {
        mNextBlockPickToken = 1;
    }
    mPendingBlockPick = BlockPickRequest{token, origin, direction, maxDistance};
    return token;
}

ports::BlockPickResult AndroidGameRuntime::pollBlockPick(uint64_t token) const {
    if (token == 0) {
        return {};
    }
    std::lock_guard lock(mBlockPickMutex);
    if (auto const it = mCompletedBlockPick.find(token); it != mCompletedBlockPick.end()) {
        return it->second;
    }
    if (mInProgressBlockPickToken == token || (mPendingBlockPick && mPendingBlockPick->token == token)) {
        return ports::BlockPickResult{
            ports::BlockPickState::Pending,
            {0, 0, 0}
        };
    }
    return {};
}

void AndroidGameRuntime::processPendingBlockPick() {
    std::optional<BlockPickRequest> req;
    {
        std::lock_guard lock(mBlockPickMutex);
        if (!isInWorld() || isDimensionTransitionScreenVisible()) {
            mPendingBlockPick.reset();
            mInProgressBlockPickToken = 0;
            return;
        }
        if (!mPendingBlockPick || mInProgressBlockPickToken != 0) {
            return;
        }
        req.swap(mPendingBlockPick);
        mInProgressBlockPickToken = req->token;
    }
    auto const             hit = pickBlockOnGameThread(req->origin, req->direction, req->maxDistance);
    ports::BlockPickResult result{};
    if (hit) {
        result.state    = ports::BlockPickState::Hit;
        result.blockPos = *hit;
    } else {
        result.state = ports::BlockPickState::Miss;
    }
    std::lock_guard lock(mBlockPickMutex);
    if (mInProgressBlockPickToken != req->token) {
        return;
    }
    mInProgressBlockPickToken = 0;
    if (mCompletedBlockPick.size() >= 64) {
        mCompletedBlockPick.clear();
    }
    mCompletedBlockPick[req->token] = result;
}

void AndroidGameRuntime::clearBlockPickState() {
    std::lock_guard lock(mBlockPickMutex);
    mPendingBlockPick.reset();
    mInProgressBlockPickToken = 0;
    mCompletedBlockPick.clear();
}

std::string AndroidGameRuntime::currentMajorLine() const {
    std::lock_guard lock(mLifecycleMutex);
    return mAnchors.majorLine;
}

void AndroidGameRuntime::setCameraOverride(bool active, float x, float y, float z, float yaw, float pitch, float fov) {
    if (!active) {
        clearCameraOverride();
        return;
    }
    auto const sanitized = core::camera::sanitizeCameraOverridePose(x, y, z, yaw, pitch, fov);
    if (!sanitized) {
        return;
    }

    {
        std::lock_guard lock(mOverrideMutex);
        mCameraOverride.active = true;
        mCameraOverride.x      = sanitized->x;
        mCameraOverride.y      = sanitized->y;
        mCameraOverride.z      = sanitized->z;
        mCameraOverride.yaw    = sanitized->yaw;
        mCameraOverride.pitch  = sanitized->pitch;
        mCameraOverride.fov    = sanitized->fov;
    }
    mCameraOverrideActive.store(true, std::memory_order_release);
    mCamDiagApplyCalls.store(0, std::memory_order_relaxed);
    mCamDiagLrcCalls.store(0, std::memory_order_relaxed);
    uint32_t const n = mCamDiagSetCalls.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n <= 3u || (n % 30u) == 0u) {
        ports::logInfo(
            "[CamDiag] set active=1 x={:.2f} y={:.2f} z={:.2f} yaw={:.2f} pitch={:.2f} n={}",
            sanitized->x,
            sanitized->y,
            sanitized->z,
            sanitized->yaw,
            sanitized->pitch,
            n
        );
    }
}

void AndroidGameRuntime::clearCameraOverride() {
    mCameraOverrideActive.store(false, std::memory_order_release);
    mTurnResetSeq.fetch_add(1u, std::memory_order_acq_rel);
    std::lock_guard lock(mOverrideMutex);
    mCameraOverride.active = false;
}

bool AndroidGameRuntime::setCameraRenderEnabled(bool enable) {
    mCameraRenderEnabled.store(enable, std::memory_order_release);
    if (!enable) {
        std::lock_guard lock(mCameraProjectionMutex);
        mRendererCameraState.reset();
        mProjectionQueue.reset();
        return true;
    }
    return isCameraRenderInstalled();
}

bool AndroidGameRuntime::isCameraRenderInstalled() const noexcept {
    return mCameraRenderEnabled.load(std::memory_order_acquire)
        && mLrcCameraPosUpdaterHooked.load(std::memory_order_acquire)
        && mLrpGetFovHooked.load(std::memory_order_acquire);
}

void AndroidGameRuntime::setViewportDimensions(int width, int height) noexcept {
    mViewportWidth.store(width > 0 ? width : 0, std::memory_order_release);
    mViewportHeight.store(height > 0 ? height : 0, std::memory_order_release);
}

std::optional<keyframe::CameraRenderState> AndroidGameRuntime::currentRendererCameraState() const {
    std::lock_guard lock(mCameraProjectionMutex);
    return mRendererCameraState;
}

std::optional<editor::graphics::RenderCameraProjection> AndroidGameRuntime::currentRenderCameraProjection() const {
    if (!isCameraRenderInstalled()) {
        return std::nullopt;
    }
    std::lock_guard lock(mCameraProjectionMutex);
    return mProjectionQueue.current();
}

void AndroidGameRuntime::useSubmittedCameraProjection() {
    std::lock_guard lock(mCameraProjectionMutex);
    mProjectionQueue.consumeSubmitted();
}

void AndroidGameRuntime::setForceHideHud(bool hide) noexcept { mForceHideHud.store(hide, std::memory_order_release); }

bool AndroidGameRuntime::isForceHideHud() const noexcept { return mForceHideHud.load(std::memory_order_acquire); }

void AndroidGameRuntime::setNativeUiCallbacks(NativeUiCallbacks callbacks) {
    std::lock_guard lock(mNativeUiCallbacksMutex);
    mNativeUiCallbacks = std::move(callbacks);
}

bool AndroidGameRuntime::isNativeUiHooked() const noexcept { return mNativeUiHooked.load(std::memory_order_acquire); }

bool AndroidGameRuntime::isWorldEnvHooked() const noexcept {
    return mDimensionGetTimeOfDayHooked.load(std::memory_order_acquire)
        || mLrpTickRainHooked.load(std::memory_order_acquire);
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
                    reinterpret_cast<void const*>(mc::stripTag(vt)),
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
            reinterpret_cast<OptionsSetViewPerspFn>(mc::stripTag(targetFn))(options, perspective);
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

        reinterpret_cast<McSetSimTimePauseFn>(mc::stripTag(a.mcSetSimTimePauseVa))(mc, paused);
    });
}

bool AndroidGameRuntime::passesWorldWriteGuardOnGameThread(ports::WorldWriteGuard const& guard, void* level) const {
    if (!mInWorld.load(std::memory_order_acquire) || isDimensionTransitionScreenVisible()) return false;
    void* const clientLevel = mClientLevel.load(std::memory_order_acquire);
    if (clientLevel && level != clientLevel) return false;

    std::lock_guard lock(mDimensionMutex);
    return (guard.expectedWorldSessionId == 0 || worldSessionId() == guard.expectedWorldSessionId)
        && (guard.expectedLevelId.empty() || mObservedLevelId.empty() || mObservedLevelId == guard.expectedLevelId)
        && (guard.expectedWorldName.empty() || mObservedWorldName.empty()
            || mObservedWorldName == guard.expectedWorldName);
}

void AndroidGameRuntime::applyWorldTimeAsync(
    int32_t                       ticks,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
) {
    enqueueGameTask(
        [this, ticks, guard, onComplete = std::move(onComplete)](void* ci) {
            EnvApplyResult result{onComplete};
            if (!isSanePtr(ci)) return;
            AndroidGameAnchors const& a = mDetourAnchors;
            if (!a.hasWorldTimeHooks()) {
                if (!mLoggedWorldTimeUnresolved.exchange(true, std::memory_order_acq_rel)) {
                    ports::logWarn("AndroidGameRuntime: Level::setTime anchor unresolved; applyWorldTime disabled");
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

void AndroidGameRuntime::setLevelSimPaused(bool paused) {
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)
        || !mDetourAnchors.hasLevelSimPauseHooks()) {
        return;
    }
    enqueueGameTask([this, paused](void* ci) {
        AndroidGameAnchors const& a = mDetourAnchors;
        if (!isSanePtr(ci) || !a.hasLevelSimPauseHooks()) return;
        uintptr_t       getLevel = a.ciGetLevelVa;
        uintptr_t const ciVt     = readField<uintptr_t>(ci, 0);
        if (isSaneAddr(ciVt) && mc::stripTag(ciVt) == mc::stripTag(a.vtableClientInstance)) {
            uintptr_t const slotFn =
                readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(ciVt)), a.ciGetLevelSlot * 8);
            if (isCodePtrInImage(slotFn, a)) getLevel = slotFn;
        }
        if (!isCodePtrInImage(getLevel, a)) return;
        void* level = reinterpret_cast<CiPtrFn>(mc::stripTag(getLevel))(ci);
        if (!isSanePtr(level)) return;

        uintptr_t       fn = a.levelSetSimPausedVa;
        uintptr_t const vt = readField<uintptr_t>(level, 0);
        if (isSaneAddr(vt)) {
            uintptr_t const slotFn =
                readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(vt)), a.levelSetSimPausedSlot * 8);
            if (isCodePtrInImage(slotFn, a)) fn = slotFn;
        }
        if (!isCodePtrInImage(fn, a)) return;
        using LevelSetSimPausedFn = void (*)(void*, bool);
        reinterpret_cast<LevelSetSimPausedFn>(mc::stripTag(fn))(level, paused);
    });
}

void AndroidGameRuntime::pinWeatherAsync(
    float rain,
    float lightning,
    float /*fog*/,
    bool                          writeFog,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
) {
    enqueueGameTask(
        [this, rain, lightning, writeFog, guard, onComplete = std::move(onComplete)](void* ci) {
            EnvApplyResult result{onComplete};
            // Android exposes only rain and lightning targets. Don't acknowledge a renderer-owned fog write.
            if (writeFog || !isSanePtr(ci)) return;
            AndroidGameAnchors const& a     = mDetourAnchors;
            bool const                ready = a.clientLevelGetDimensionSlot >= 0 && a.dimensionWeatherOff >= 0
                            && a.weatherRainTargetOff >= 0 && a.weatherLightningTargetOff >= 0
                            && isCodePtrInImage(a.ciGetLevelVa, a) && a.ciGetLevelSlot >= 0;
            if (!ready) {
                if (!mLoggedWeatherPinUnresolved.exchange(true, std::memory_order_acq_rel)) {
                    ports::logWarn("AndroidGameRuntime: weather pin anchors unresolved; pinWeather disabled");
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
            result.applied = pinWeatherOnGameThread(level, rain, lightning);
        },
        /*notifyOnDiscard=*/true
    );
}

void AndroidGameRuntime::setDaylightCycleStoppedAsync(
    bool                          stopped,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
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
                    ports::logWarn(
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

int32_t AndroidGameRuntime::readLocalDimensionId() const noexcept {
    // Replay tick thread: the game thread publishes the id from onClientInstanceUpdate.
    return mLocalDimensionId.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::hasObservedLocalDimension() const noexcept { return mLocalDimensionReadLatch.hasObserved(); }

bool AndroidGameRuntime::isDimensionTransitionScreenVisible() const noexcept {
    // Same thread split as readLocalDimensionId: the thunks run on the game thread only.
    return mDimensionTransitionScreen.load(std::memory_order_acquire);
}

ports::DimensionTransitionSnapshot AndroidGameRuntime::readDimensionTransitionSnapshot() const noexcept {
    std::lock_guard                    lock(mDimensionMutex);
    ports::DimensionTransitionSnapshot snapshot;
    snapshot.localDimensionId     = readLocalDimensionId();
    snapshot.playerAvailable      = mLocalPlayerAvailable;
    snapshot.clientAvailable      = mClientAvailable;
    snapshot.waitingForAck        = mLocalDimensionWaitingForAck;
    snapshot.loadingScreenVisible = isDimensionTransitionScreenVisible();
    snapshot.readyToRender        = isInWorld() && snapshot.clientAvailable && !snapshot.loadingScreenVisible;
    return snapshot;
}

void AndroidGameRuntime::clearDimensionRuntime(bool endSession) {
    std::optional<PendingDimensionTeleport> pending;
    {
        std::scoped_lock lock(mDimensionMutex, mTickDedupMutex);
        if (endSession) {
            mWorldSessionId.store(0, std::memory_order_release);
            mObservedLevelId.clear();
            mObservedWorldName.clear();
        }
        mClientLevel.store(nullptr, std::memory_order_release);
        mServerLevelAtomic.store(nullptr, std::memory_order_release);
        mClientTickDeduplicator.reset();
        mLocalDimensionId.store(-1, std::memory_order_release);
        mDimensionTransitionScreen.store(false, std::memory_order_release);
        mClientAvailable             = false;
        mLocalPlayerAvailable        = false;
        mLocalDimensionWaitingForAck = false;
        mLocalIdentityWorldSessionId = 0;
        mLocalPlayerUniqueId.reset();
        mLocalPlayerRuntimeId = 0;
        mLocalPlayerUuid      = {};
        mServerLevel          = nullptr;
        mLoopbackSender       = nullptr;
        ++mDimensionRequestSerial;
        pending.swap(mPendingDimensionTeleport);
    }
    if (pending && pending->completion) {
        pending->completion({pending->request.generation, ports::DimensionTeleportStatus::Cancelled});
    }
}

void AndroidGameRuntime::requestDimensionTeleport(
    ports::DimensionTeleportRequest      request,
    ports::IDimensionRuntime::Completion completion
) {
    using Status = ports::DimensionTeleportStatus;
    if (request.cancellation.isCancelled()) {
        if (completion) completion({request.generation, Status::Cancelled});
        return;
    }
    std::unique_lock lock(mDimensionMutex);
    auto const&      a      = mDetourAnchors;
    char const*      reason = nullptr;
    if (mStopping.load()) reason = "runtime stopping";
    else if (!request.targetPose) reason = "missing target pose";
    else if (!a.hasDimensionTeleportHooks() || !mServerSubTickHooked.load()) reason = "missing server hooks";
    else if (!isSanePtr(mServerLevel)) reason = "missing server level";
    else if (!mLocalPlayerUuid[0] && !mLocalPlayerUuid[1]) reason = "missing player UUID";
    if (reason) {
        lock.unlock();
        ports::logWarn("AndroidGameRuntime: dimension teleport {} failed: {}", request.generation, reason);
        if (completion) completion({request.generation, Status::Failed});
        return;
    }
    auto const serial = ++mDimensionRequestSerial;
    PendingDimensionTeleport
         task{std::move(request), std::move(completion), mLocalPlayerUuid, readLocalDimensionId(), mServerLevel};
    auto previous = std::exchange(mPendingDimensionTeleport, std::nullopt);
    if (previous && previous->completion) {
        // Complete the old request before publishing its replacement. The callback may re-enter or leave the world.
        lock.unlock();
        previous->completion({previous->request.generation, Status::Cancelled});
        lock.lock();
    }
    if (serial != mDimensionRequestSerial || mStopping.load() || task.request.cancellation.isCancelled()) {
        lock.unlock();
        if (task.completion) task.completion({task.request.generation, Status::Cancelled});
        return;
    }
    mPendingDimensionTeleport.emplace(std::move(task));
    lock.unlock();
}

bool AndroidGameRuntime::executeDimensionTeleport(void* serverLevel, PendingDimensionTeleport const& task) {
    auto const& a       = mDetourAnchors;
    auto const& request = task.request;
    auto const  target  = request.targetDimensionId;
    if (task.fromDim < 0 || target < 0 || request.cancellation.isCancelled() || mStopping.load()) return false;
    auto const getDimension = resolveInstanceVtableFn(
        serverLevel,
        a.serverLevelGetOrCreateDimensionSlot,
        a.serverLevelGetOrCreateDimensionVa,
        a
    );
    if (!getDimension) return false;
    // Discard the WeakRef without releasing its control block, as in pinWeatherOnGameThread.
    WeakRefSret const dimRef = reinterpret_cast<GetDimensionFn>(getDimension)(serverLevel, target);
    if (!isSanePtr(dimRef.ptr)) return false;
    using GetPlayerFn    = void* (*)(void*, uint64_t const*);
    auto const getPlayer = resolveInstanceVtableFn(serverLevel, a.serverLevelGetPlayerByUuidSlot, 0, a);
    if (!getPlayer) return false;
    void* const serverPlayer = reinterpret_cast<GetPlayerFn>(getPlayer)(serverLevel, task.uuid.data());
    if (!isSanePtr(serverPlayer) || request.cancellation.isCancelled() || mStopping.load()) return false;

    struct Position {
        float x, y, z;
    };
    auto const&    pose = *request.targetPose;
    Position const toPos{pose.x, pose.y - 1.62f, pose.z};
    if (request.relocateWithinDimension && task.fromDim == target) {
        using TeleportFn    = void (*)(void*, Position const*, bool, int32_t, int32_t, bool);
        auto const teleport = resolveInstanceVtableFn(serverPlayer, a.actorTeleportToSlot, 0, a);
        if (!teleport) return false;
        reinterpret_cast<TeleportFn>(teleport)(serverPlayer, &toPos, true, 0, 1, false);
    } else {
        struct RawChangeDimensionRequest {
            int32_t  state, fromDim, toDim;
            Position fromPos, toPos;
            uint8_t  usePortal, respawn;
            uint16_t padding;
            void*    agentTag;
        };
        static_assert(sizeof(RawChangeDimensionRequest) == 0x30);
        using ChangeFn    = void (*)(void*, void*, RawChangeDimensionRequest*);
        auto const change = resolveInstanceVtableFn(serverLevel, a.levelRequestPlayerChangeDimensionSlot, 0, a);
        if (!change) return false;
        RawChangeDimensionRequest req{0, task.fromDim, target, toPos, toPos, 0, 0, 0, nullptr};
        reinterpret_cast<ChangeFn>(change)(serverLevel, serverPlayer, &req);
    }
    return true;
}

bool AndroidGameRuntime::sendDimensionChangeAck() {
    auto const& a = mDetourAnchors;
    void*       sender;
    uint64_t    runtimeId;
    {
        std::lock_guard lock(mDimensionMutex);
        if (mStopping.load() || !a.hasDimensionAckHooks() || !mLoopbackSendHooked.load()
            || !loadOrigPtr(mOrigLoopbackSend) || !isSanePtr(mLoopbackSender) || !mLocalPlayerRuntimeId)
            return false;
        sender    = mLoopbackSender;
        runtimeId = mLocalPlayerRuntimeId;
    }
    return runOnGameThreadSync([this, sender, runtimeId] {
        TrampolineLease lease;
        {
            std::lock_guard lock(mDimensionMutex);
            if (mStopping.load() || mLoopbackSender != sender || mLocalPlayerRuntimeId != runtimeId) return false;
        }
        auto const origLoopbackSend = reinterpret_cast<LoopbackSendFn>(loadOrigPtr(mOrigLoopbackSend));
        if (!origLoopbackSend) return false;
        auto pkt = createNativePacket(36);
        if (!pkt.ptr) return false;
        writeField(pkt.ptr, mDetourAnchors.packets.playerActionActionOff, int32_t{14});
        writeField(pkt.ptr, mDetourAnchors.packets.playerActionRuntimeIdOff, runtimeId);
        origLoopbackSend(sender, pkt.ptr);
        releaseNativeSharedPtr(pkt);
        return true;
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

        reinterpret_cast<McSetSimTimeScaleFn>(mc::stripTag(a.mcSetSimTimeScaleVa))(mc, clamped);
    });
}

std::vector<state::ViewportEntityView> AndroidGameRuntime::queryWorldEntities() const {
    WorldEntitiesProvider provider;
    {
        std::lock_guard lock(mWorldEntitiesProviderMutex);
        provider = mWorldEntitiesProvider;
    }
    if (provider) {
        if (auto provided = provider(); provided.has_value()) {
            std::vector<state::ViewportEntityView> out;
            out.reserve(provided->size());
            for (auto& snap : *provided) {
                state::ViewportEntityView view{};
                view.choice   = std::move(snap.choice);
                view.label    = std::move(snap.label);
                view.x        = snap.x;
                view.y        = snap.y;
                view.z        = snap.z;
                view.height   = snap.height;
                view.distance = snap.distance;
                view.recorder = snap.recorder;
                view.player   = snap.player;
                view.mob      = snap.mob;
                view.filter   = snap.filter;
                out.push_back(std::move(view));
            }
            return out;
        }
    }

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
                    ports::logWarn("AndroidGameRuntime: game-thread task threw");
                }
            }
        }
        std::lock_guard lock(mTaskMutex);
        --mRunningGameTasks;
    }
}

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
        ports::logInfo("AndroidGameRuntime: GUI scale changed from {} to {}", previous, scale);
    }
}

void AndroidGameRuntime::updateLocalDimensionSnapshot(void* ci) noexcept {
    AndroidGameAnchors const& a = mDetourAnchors;

    bool transition = false;
    if (isSanePtr(ci) && a.hasDimensionTransitionScreenHooks()) {
        if (isCodePtrInImage(a.ciIsProgressScreenVa, a)) {
            transition = reinterpret_cast<CiBoolFn>(mc::stripTag(a.ciIsProgressScreenVa))(ci);
        }
        if (!transition && isCodePtrInImage(a.ciIsWorldLoadingProgressScreenVa, a)) {
            transition = reinterpret_cast<CiBoolFn>(mc::stripTag(a.ciIsWorldLoadingProgressScreenVa))(ci);
        }
    }
    bool const clientAvailable = mInWorld.load(std::memory_order_acquire) && isSanePtr(ci);
    void*      lp              = nullptr;
    if (clientAvailable && isCodePtrInImage(a.ciGetLocalPlayerVa, a)) {
        lp = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    }
    uint8_t                 waiting{};
    std::optional<int64_t>  uniqueId;
    uint64_t                runtimeId{};
    std::array<uint64_t, 2> uuid{};

    // Dimension id is the DimensionTypeComponent reached from the Actor pointer itself, not an Actor
    // field and not Actor+8. The getter aborts when the component is missing, so it runs only on the
    // game thread, only for a local player already spawned in the world, and only after a fault-safe
    // probe of the same entt layout says the component is present. Otherwise the cache stays -1.
    int32_t id = -1;
    if (isSanePtr(lp)) {
        uintptr_t const actorAddress = reinterpret_cast<uintptr_t>(lp);
        auto const      probe        = [actorAddress](uint32_t component, int32_t stride, int32_t offset, auto& value) {
            if (stride <= 0 || offset < 0) return;
            auto const result = probeEntityComponentBytes(
                readProcessMemory,
                actorAddress,
                component,
                stride,
                offset,
                &value,
                sizeof(value)
            );
            if (result.stage != ProbeStage::ok) value = {};
        };
        probe(kLocalPlayerDimensionWaitComponentId, a.dimensionWaitComponentStride, 0, waiting);
        probe(kRuntimeIdComponentId, sizeof(runtimeId), 0, runtimeId);
        uniqueId = probeEnttActorComponent<int64_t>(actorAddress, kActorUniqueIdComponentId);
        probe(kUserEntityIdentifierComponentId, a.userEntityIdComponentStride, a.userEntityIdUuidOff, uuid);
        if (a.hasLocalDimensionHooks() && isCodePtrInImage(a.dimensionTypeGetterVa, a)) {
            // The getter and the probe both take the Actor pointer unchanged. Adding 8 lands the
            // registry and entity loads on the wrong fields.
            if (!mLoggedDimensionProbeBase) {
                mLoggedDimensionProbeBase = true;
                ports::logInfo("AndroidGameRuntime: [DimProbe] base={:#x} actor={:#x}", actorAddress, actorAddress);
            }
            ProbeResult const probed = probeDimensionTypeComponent(
                [](uintptr_t address, size_t bytes, void* out) noexcept {
                    return readProcessMemory(address, bytes, out);
                },
                actorAddress
            );
            if (probed.stage != ProbeStage::ok) {
                uint64_t const frame = mUpdateTicks.load(std::memory_order_relaxed);
                if (frame - mDimensionProbeLogTick >= 20u) {
                    mDimensionProbeLogTick = frame;
                    ports::logInfo(
                        "AndroidGameRuntime: [DimProbe] stage={} reg={:#x} id={:#x} buckets={} node={:#x} page={} "
                        "pages={} raw={:#x}",
                        probeStageName(probed.stage),
                        probed.registry,
                        probed.entityId,
                        probed.bucketCount,
                        probed.nodeIndex,
                        probed.pageIndex,
                        probed.pageCount,
                        probed.raw
                    );
                }
            } else {
                if (!mLoggedDimensionProbe.exchange(true, std::memory_order_acq_rel)) {
                    ports::logInfo("AndroidGameRuntime: [DimProbe] ok");
                }
                int32_t const raw = reinterpret_cast<DimensionTypeGetterFn>(mc::stripTag(a.dimensionTypeGetterVa))(lp);
                if (raw >= 0) {
                    id                     = raw;
                    int32_t const previous = mLocalDimensionId.load(std::memory_order_relaxed);
                    if (!mLoggedDimensionId.exchange(true, std::memory_order_acq_rel) || previous != id) {
                        ports::logInfo("AndroidGameRuntime: local dimension id {}", id);
                    }
                }
            }
        }
    }
    std::lock_guard lock(mDimensionMutex);
    if (mStopping.load(std::memory_order_acquire)) return;
    mClientAvailable             = clientAvailable;
    mLocalPlayerAvailable        = isSanePtr(lp);
    mLocalDimensionWaitingForAck = waiting != 0;
    mLocalIdentityWorldSessionId = mWorldSessionId.load(std::memory_order_acquire);
    mLocalPlayerUniqueId         = uniqueId;
    mLocalPlayerRuntimeId        = runtimeId;
    mLocalPlayerUuid             = uuid;
    mDimensionTransitionScreen.store(transition, std::memory_order_release);
    // A later frame that cannot read again keeps the latch: one successful id makes reads supported.
    mLocalDimensionReadLatch.observe(id);
    mLocalDimensionId.store(id, std::memory_order_release);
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
    std::string    name = decodeAndFreeMcString(raw, mMcDeleteFn.load(std::memory_order_acquire));

    std::lock_guard lock(mScreenMutex);
    mTopScreen = std::move(name);
    return ss;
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
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(llcVt)), anchors.llcGetBasePathSlot * 8);
    if (!isCodePtrInImage(fn, anchors)) {
        return;
    }

    using LlcGetBasePathFn = McLibcxxString (*)(void* llc);
    McLibcxxString raw     = reinterpret_cast<LlcGetBasePathFn>(mc::stripTag(fn))(llc);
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

void AndroidGameRuntime::resetTurnTrackingState() noexcept {
    mTurnTickWatchActive        = false;
    mTurnTrackValid             = false;
    mTurnFramesWithoutLevelTick = 0;
}

void AndroidGameRuntime::applyCameraOverrideOnGameThread(
    void*                     ci,
    AndroidGameAnchors const& anchors,
    bool                      beforeUpdate
) noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(ci)) {
        resetTurnTrackingState();
        return;
    }

    if (!mCameraOverrideActive.load(std::memory_order_acquire)) {
        resetTurnTrackingState();
        return;
    }

    CameraOverrideState ov{};
    {
        std::lock_guard lock(mOverrideMutex);
        ov = mCameraOverride;
    }
    uint64_t const curResetSeq = mTurnResetSeq.load(std::memory_order_acquire);
    if (!ov.active) {
        resetTurnTrackingState();
        return;
    }

    bool inGame = false;
    if (isCodePtrInImage(anchors.ciIsInGameVa, anchors)) {
        inGame = reinterpret_cast<CiBoolFn>(mc::stripTag(anchors.ciIsInGameVa))(ci);
    } else if (isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        inGame = isSanePtr(reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(anchors.ciGetLocalPlayerVa))(ci));
    }
    if (!inGame) {
        resetTurnTrackingState();
        return;
    }

    void* lp = nullptr;
    if (isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        lp = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(anchors.ciGetLocalPlayerVa))(ci);
    }
    if (!isSanePtr(lp)) {
        resetTurnTrackingState();
        return;
    }

    void* svc     = (anchors.actorStateVectorOff >= 0) ? readField<void*>(lp, anchors.actorStateVectorOff) : nullptr;
    void* rotComp = (anchors.actorRotationOff >= 0) ? readField<void*>(lp, anchors.actorRotationOff) : nullptr;

    if (isSanePtr(svc)) {
        StateVectorData sv{};
        sv.pos      = Vec3Data{ov.x, ov.y, ov.z};
        sv.posPrev  = sv.pos;
        sv.posDelta = Vec3Data{0.0f, 0.0f, 0.0f};
        writeField<StateVectorData>(svc, 0, sv);
    }

    if (!isSanePtr(rotComp)) {
        return;
    }

    uint64_t const curLevelTick = mLevelTicks.load(std::memory_order_acquire);
    if (beforeUpdate) {
        if (!mTurnTickWatchActive) {
            mTurnTickWatchActive        = true;
            mTurnLastSeenLevelTick      = curLevelTick;
            mTurnFramesWithoutLevelTick = 0;
        } else if (curLevelTick == mTurnLastSeenLevelTick) {
            ++mTurnFramesWithoutLevelTick;
        } else {
            mTurnLastSeenLevelTick      = curLevelTick;
            mTurnFramesWithoutLevelTick = 0;
        }
    }

    bool simPaused = (mTurnFramesWithoutLevelTick >= 6u);
    if (!simPaused && anchors.ciMinecraftOff >= 0 && isCodePtrInImage(anchors.mcGetSimPausedVa, anchors)) {
        void* mc = readField<void*>(ci, anchors.ciMinecraftOff);
        if (isSanePtr(mc)) {
            simPaused = reinterpret_cast<McBoolFn>(mc::stripTag(anchors.mcGetSimPausedVa))(mc);
        }
    }

    bool const hasApplyTurnDelta = isCodePtrInImage(anchors.lpApplyTurnDeltaVa, anchors);
    if (!hasApplyTurnDelta || simPaused) {
        ActorRotationData rot{};
        rot.pitch     = ov.pitch;
        rot.yaw       = ov.yaw;
        rot.prevPitch = ov.pitch;
        rot.prevYaw   = ov.yaw;
        writeField<ActorRotationData>(rotComp, 0, rot);
        mTurnTrackValid = false;
    } else if (!beforeUpdate) {
        ActorRotationData rot{};
        rot.pitch     = ov.pitch;
        rot.yaw       = ov.yaw;
        rot.prevPitch = ov.pitch;
        rot.prevYaw   = ov.yaw;
        writeField<ActorRotationData>(rotComp, 0, rot);
    } else {
        bool const resetOccurred = !mTurnTrackValid || (curResetSeq != mTurnTrackLastResetSeq);
        if (resetOccurred) {
            ActorRotationData const curRot = readField<ActorRotationData>(rotComp, 0);
            float const             dYaw   = core::camera::wrapDegrees180(ov.yaw - curRot.yaw);
            float const             dPitch = ov.pitch - curRot.pitch;
            if (std::fabs(dYaw) > 0.01f || std::fabs(dPitch) > 0.01f) {
                Vec2Data const delta{-dPitch, dYaw};
                reinterpret_cast<LpApplyTurnDeltaFn>(mc::stripTag(anchors.lpApplyTurnDeltaVa))(lp, &delta);
            }
            mTurnTrackValid        = true;
            mTurnTrackLastResetSeq = curResetSeq;
            mTurnTrackTargetYaw    = ov.yaw;
            mTurnTrackTargetPitch  = ov.pitch;
        } else {
            float const dYaw   = core::camera::wrapDegrees180(ov.yaw - mTurnTrackTargetYaw);
            float const dPitch = ov.pitch - mTurnTrackTargetPitch;
            if (std::fabs(dYaw) > 0.01f || std::fabs(dPitch) > 0.01f) {
                Vec2Data const delta{-dPitch, dYaw};
                reinterpret_cast<LpApplyTurnDeltaFn>(mc::stripTag(anchors.lpApplyTurnDeltaVa))(lp, &delta);
                mTurnTrackTargetYaw   = ov.yaw;
                mTurnTrackTargetPitch = ov.pitch;
            }
        }
    }

    uint32_t const n = mCamDiagApplyCalls.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n <= 3u || (n % 30u) == 0u) {
        Vec3Data const          pos = isSanePtr(svc) ? readField<Vec3Data>(svc, 0) : Vec3Data{};
        ActorRotationData const rot = readField<ActorRotationData>(rotComp, 0);
        ports::logInfo(
            "[CamDiag] apply readback x={:.2f} y={:.2f} z={:.2f} yaw={:.2f} pitch={:.2f} "
            "wantYaw={:.2f} wantPitch={:.2f} paused={} turnDelta={} n={}",
            pos.x,
            pos.y,
            pos.z,
            rot.yaw,
            rot.pitch,
            ov.yaw,
            ov.pitch,
            simPaused ? 1 : 0,
            hasApplyTurnDelta ? 1 : 0,
            n
        );
    }
}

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
    }
    mGameThreadId.store(std::this_thread::get_id(), std::memory_order_release);

    AndroidGameAnchors const& anchors = mDetourAnchors;
    if (!mStopping.load(std::memory_order_acquire) && isSanePtr(ci)) {
        captureItemRegistryOnGameThread();
        applyCameraOverrideOnGameThread(ci, anchors, true);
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

    bool inGame = false;
    if (isCodePtrInImage(anchors.ciIsInGameVa, anchors)) {
        inGame = reinterpret_cast<CiBoolFn>(mc::stripTag(anchors.ciIsInGameVa))(ci);
    } else if (isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        inGame = isSanePtr(reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(anchors.ciGetLocalPlayerVa))(ci));
    }
    mInWorld.store(inGame, std::memory_order_release);
    if (prevInWorld && !inGame) {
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
            auto const session = mWorldSessionCounter.fetch_add(1, std::memory_order_relaxed) + 1;
            mWorldSessionId.store(session, std::memory_order_release);
        }
        mClientLevel.store(isSanePtr(clientLevel) ? clientLevel : nullptr, std::memory_order_release);
    }
    bool const endSession = exitedWorldOrServer || leaveFinishedEdge;
    if ((prevInWorld && !inGame) || endSession) clearDimensionRuntime(endSession);
    if (endSession) {
        if (exitedWorldOrServer) clearCapturedNetworkState();
        ports::logInfo(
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

    applyCameraOverrideOnGameThread(ci, anchors, false);

    void* lp = nullptr;
    if (inGame && isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        lp = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(anchors.ciGetLocalPlayerVa))(ci);
    }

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

    if (mReplayIsolationActive.load(std::memory_order_acquire) || (tick % 15u) == 1u) {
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
        using Status          = ports::DimensionTeleportStatus;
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

void AndroidGameRuntime::onLoopbackSend(void* sender, void* packet) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire)) {
        {
            std::lock_guard lock(mDimensionMutex);
            if (!mStopping.load()) mLoopbackSender = sender;
        }
        mObservedPackets.fetch_add(1u, std::memory_order_relaxed);
        mPacketsSinceTick.fetch_add(1u, std::memory_order_relaxed);

        if (mReplayIsolationActive.load(std::memory_order_acquire) && isSanePtr(packet)) {
            int const rawPacketId = getPacketId(packet, mDetourAnchors);
            if (rawPacketId >= 0 && rawPacketId <= 0xFFFF) {
                auto const packetId = static_cast<uint16_t>(rawPacketId);
                if (packetId == core::protocol::PacketIds::SubChunkRequestPacket) {
                    uint64_t const n         = mSubChunkRequestCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                    bool           oversized = false;
                    std::string    payload   = serializePacket(
                        packet,
                        mDetourAnchors,
                        mMcDeleteFn.load(std::memory_order_acquire),
                        &oversized
                    );
                    if (oversized) {
                        warnOversizedPacket(packetId);
                        return;
                    }
                    if (!payload.empty()) {
                        if (!mLoggedFirstSubChunkReqBytes.exchange(true, std::memory_order_acq_rel)) {
                            static constexpr char kHex[]     = "0123456789abcdef";
                            std::size_t const     previewLen = std::min<std::size_t>(payload.size(), 20u);
                            std::string           hexPreview;
                            hexPreview.reserve(previewLen * 3u);
                            for (std::size_t i = 0; i < previewLen; ++i) {
                                if (i > 0) {
                                    hexPreview.push_back(' ');
                                }
                                auto const b = static_cast<uint8_t>(payload[i]);
                                hexPreview.push_back(kHex[(b >> 4) & 0x0Fu]);
                                hexPreview.push_back(kHex[b & 0x0Fu]);
                            }
                            if (auto* host = ports::tryPlatformHost()) {
                                host->log(
                                    ports::LogLevel::Info,
                                    "AndroidGameRuntime: first SubChunkRequestPacket bytes="
                                        + std::to_string(payload.size()) + " head=[" + hexPreview + "]"
                                );
                            }
                        }
                        std::lock_guard lock(mPendingSubChunkRequestsMutex);
                        if (mPendingSubChunkRequests.size() < 256u) {
                            mPendingSubChunkRequests.push_back(std::move(payload));
                        }
                    }
                    if (n <= 5u || (n % 25u) == 0u) {
                        if (auto* host = ports::tryPlatformHost()) {
                            host->log(
                                ports::LogLevel::Info,
                                "AndroidGameRuntime: intercepted SubChunkRequestPacket #" + std::to_string(n)
                                    + " during replay"
                            );
                        }
                    }
                    return;
                }
                if (core::protocol::shouldDropClientToServerPacketDuringReplay(packetId)) {
                    return;
                }
            }
        }
    }

    auto orig = reinterpret_cast<LoopbackSendFn>(loadOrigPtr(mOrigLoopbackSend));
    if (orig) {
        orig(sender, packet);
    }
}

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
        ports::logInfo("AndroidGameRuntime: captured ScreenModel via {}", source ? source : "unknown");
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

bool AndroidGameRuntime::onOptionsGetHideHud(void* self) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (mForceHideHud.load(std::memory_order_acquire) && !mStopping.load(std::memory_order_acquire)) {
        return true;
    }
    auto orig = reinterpret_cast<OptionsGetBoolFn>(loadOrigPtr(mOrigOptionsGetHideHud));
    return orig ? orig(self) : false;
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
                        }
                        leavePauseScreen(ctrl);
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

uint32_t AndroidGameRuntime::onHudScreenControllerTick(void* ctrl) {
    DetourDepthGuard depthGuard(mActiveDetours);
    captureScreenModelFromController(ctrl, "hudTick");
    auto     orig  = reinterpret_cast<MscTickFn>(loadOrigPtr(mOrigHscTick));
    uint32_t dirty = orig ? orig(ctrl) : 0u;

    if (!mStopping.load(std::memory_order_acquire)) {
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

void const* AndroidGameRuntime::getOrCreateProxyDispatcher(void const* origHandler) {
    if (!mProxyRegistry || !isSanePtr(origHandler)) {
        return nullptr;
    }

    {
        std::shared_lock readLock(mProxyRegistry->mutex);
        auto const       it = mProxyRegistry->byOriginal.find(origHandler);
        if (it != mProxyRegistry->byOriginal.end()) {
            return it->second;
        }
    }

    AndroidGameAnchors const& a = mDetourAnchors;
    if (a.packetHandlerOff < 0 || a.dispatcherHandleSlot < 0) {
        return nullptr;
    }
    uintptr_t const vt = readField<uintptr_t>(origHandler, 0);
    if (!isSaneAddr(vt)) {
        return nullptr;
    }
    uintptr_t const handleFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(vt)), a.dispatcherHandleSlot * 8);
    if (!isCodePtrInImage(handleFnVa, a)) {
        return nullptr;
    }

    std::unique_lock writeLock(mProxyRegistry->mutex);
    auto const       it = mProxyRegistry->byOriginal.find(origHandler);
    if (it != mProxyRegistry->byOriginal.end()) {
        return it->second;
    }

    ProxyDispatcher& created = mProxyRegistry->storage.emplace_back(
        ProxyDispatcher{
            kProxyDispatcherVtable,
            origHandler,
            reinterpret_cast<DispatcherHandleFn>(mc::stripTag(handleFnVa)),
            a.packetHandlerOff,
        }
    );
    mProxyRegistry->byOriginal.emplace(origHandler, &created);
    return &created;
}

uintptr_t AndroidGameRuntime::getOrCreateProxyPacketVtable(uintptr_t origVtable) {
    auto const& a    = mDetourAnchors;
    int const   slot = a.packetReadWithCtxSlot;
    if (!mProxyRegistry || slot < 0 || slot >= ProxyPacketVtable::kCapacity || !isSaneAddr(origVtable)) return 0;

    auto& registry = *mProxyRegistry;
    {
        std::shared_lock lock(registry.mutex);
        auto const       it = registry.packetByOriginal.find(origVtable);
        if (it != registry.packetByOriginal.end()) return reinterpret_cast<uintptr_t>(it->second->slots);
        if (registry.packetVtables.contains(origVtable)) return 0;
    }

    auto const* origSlots = reinterpret_cast<uintptr_t const*>(mc::stripTag(origVtable));
    int         count     = 0;
    while (count < ProxyPacketVtable::kCapacity && isCodePtrInImage(origSlots[count], a)) ++count;
    if (count <= slot) return 0;

    std::unique_lock lock(registry.mutex);
    auto const       it = registry.packetByOriginal.find(origVtable);
    if (it != registry.packetByOriginal.end()) return reinterpret_cast<uintptr_t>(it->second->slots);

    auto& created             = registry.packetTables.emplace_back();
    created.origVtable        = origVtable;
    created.origReadWithCtxFn = reinterpret_cast<PacketReadWithCtxFn>(mc::stripTag(origSlots[slot]));
    created.offsetToTop       = origSlots[-2];
    created.typeInfo          = origSlots[-1];
    std::copy_n(origSlots, count, created.slots);
    created.slots[slot] = reinterpret_cast<uintptr_t>(&ProxyRegistry::proxyPacketReadWithCtx);
    auto const vt       = reinterpret_cast<uintptr_t>(created.slots);
    registry.packetByOriginal.emplace(origVtable, &created);
    registry.packetVtables.emplace(vt);
    return vt;
}

void AndroidGameRuntime::clearCapturedNetworkState() {
    {
        std::lock_guard lock(mNetCaptureMutex);
        mHasServerNetId.store(false, std::memory_order_release);
        mClientNetworkHandler.store(nullptr, std::memory_order_release);
        mCapturedServerNetId.fill(0);
    }
    clearBlockPickState();
}

AndroidGameRuntime::RawSharedPtr AndroidGameRuntime::onCreatePacket(int packetId) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<CreatePacketFn>(loadOrigPtr(mOrigCreatePacket));
    if (!orig) {
        return {};
    }

    RawSharedPtr sp = orig(packetId);
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(sp.ptr)) {
        return sp;
    }

    int32_t const handlerOff = mDetourAnchors.packetHandlerOff;
    if (handlerOff < 0) {
        return sp;
    }

    void const* origHandler = readField<void const*>(sp.ptr, handlerOff);
    if (!isSanePtr(origHandler)) {
        return sp;
    }
    if (readField<void const*>(origHandler, 0) == static_cast<void const*>(kProxyDispatcherVtable)) {
        return sp;
    }

    void const* proxy = getOrCreateProxyDispatcher(origHandler);
    if (proxy != nullptr) {
        writeField<void const*>(sp.ptr, handlerOff, proxy);
        if (auto const proxyVt = getOrCreateProxyPacketVtable(readField<uintptr_t>(sp.ptr, 0))) {
            writeField(sp.ptr, 0, proxyVt);
        }
    }
    return sp;
}

void AndroidGameRuntime::onProxyHandle(void const* dispatcher, void const* netId, void* callback, RawSharedPtr* pktSp) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!isSanePtr(dispatcher)) {
        return;
    }
    auto const* self = static_cast<ProxyDispatcher const*>(dispatcher);
    void*       pkt  = (isSanePtr(pktSp) && isSanePtr(pktSp->ptr)) ? pktSp->ptr : nullptr;

    // Packets dispatched without a read still have the temporary vtable.
    if (pkt && mProxyRegistry) {
        auto const       vt = readField<uintptr_t>(pkt, 0);
        std::shared_lock lock(mProxyRegistry->mutex);
        if (mProxyRegistry->packetVtables.contains(vt)) {
            if (auto const* proxy = ProxyRegistry::fromSlots(vt)) writeField(pkt, 0, proxy->origVtable);
        }
    }
    ReadPacketCapture read;
    if ((gReadPacket.valid || gReadPacket.decodedWithoutCapture) && gReadPacket.packet == pkt) {
        read = std::exchange(gReadPacket, ReadPacketCapture{});
    }

    // Always restore the original handler first so downstream code observes the real singleton.
    if (pkt != nullptr && self->handlerOff >= 0) {
        writeField<void const*>(pkt, self->handlerOff, self->origHandler);
    }

    auto forward = [&]() {
        if (self->origHandleFn != nullptr) {
            self->origHandleFn(self->origHandler, netId, callback, pktSp);
        }
    };

    if (mStopping.load(std::memory_order_acquire) || pkt == nullptr || !isSanePtr(callback)) {
        forward();
        return;
    }

    AndroidGameAnchors const& a        = mDetourAnchors;
    uintptr_t const           cbVtable = readField<uintptr_t>(callback, 0);
    bool const                isClientHandler =
        (a.vtableClientNetworkHandler != 0) && (mc::stripTag(cbVtable) == mc::stripTag(a.vtableClientNetworkHandler));
    if (!isClientHandler) {
        forward();
        return;
    }

    if (isSanePtr(netId)
        && (mClientNetworkHandler.load(std::memory_order_acquire) != callback
            || !mHasServerNetId.load(std::memory_order_acquire))) {
        std::lock_guard lock(mNetCaptureMutex);
        std::memcpy(mCapturedServerNetId.data(), netId, kNetworkIdentifierBytes);
        mClientNetworkHandler.store(callback, std::memory_order_release);
        mHasServerNetId.store(true, std::memory_order_release);
    }

    bool const isInjected = (pkt == mInjectingPacket.load(std::memory_order_acquire));
    bool const isolating  = mReplayIsolationActive.load(std::memory_order_acquire);
    bool const recording  = mRecordingPacketsActive.load(std::memory_order_acquire);

    bool const observeIdentity = a.packets.hasStartGameWorldIdentity();
    if (!isInjected && (isolating || recording || observeIdentity)) {
        int const rawPacketId = getPacketId(pkt, a);
        if (rawPacketId >= 0 && rawPacketId <= 0xFFFF) {
            auto const packetId = static_cast<uint16_t>(rawPacketId);

            // StartGame can arrive before recording or replay isolation is enabled.
            if (observeIdentity && packetId == core::protocol::PacketIds::StartGame) {
                auto const*     bytes     = static_cast<uint8_t const*>(pkt);
                auto const      levelId   = viewMcLibcxxString(bytes + a.packets.startGameLevelIdOff);
                auto const      worldName = viewMcLibcxxString(bytes + a.packets.startGameLevelNameOff);
                std::lock_guard lock(mDimensionMutex);
                mObservedLevelId   = levelId.substr(0, 256);
                mObservedWorldName = worldName.substr(0, 256);
            }

            if (isolating) {
                core::protocol::ReplayPacketIsolationContext context;
                context.replayActive                = isolating;
                context.worldJoined                 = mReplayWorldJoined.load(std::memory_order_acquire);
                context.dimensionTransitionPending  = mDimensionTransitionScreen.load(std::memory_order_acquire);
                context.injected                    = isInjected;
                context.filterMovementPackets       = true;
                context.dropLocalServerWorldPackets = true;
                if (core::protocol::decideReplayPacketIsolation(context, packetId)
                    == core::protocol::ReplayPacketIsolation::Drop) {
                    if (packetId == core::protocol::PacketIds::FullChunkData) {
                        uint64_t const n = mDroppedLocalFullChunkCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (n <= 3u) {
                            if (auto* host = ports::tryPlatformHost()) {
                                host->log(
                                    ports::LogLevel::Info,
                                    "AndroidGameRuntime: dropped local server FullChunkData #" + std::to_string(n)
                                        + " during replay"
                                );
                            }
                        }
                    }
                    return;
                }
            }

            if (recording && !read.decodedWithoutCapture) {
                auto const semantics = packet::describePacketLifecycle(packetId);
                if (semantics.lifecycle != packet::PacketLifecycle::Ignore
                    || packet::isEntityMovementPacket(packetId)) {
                    PacketRecordCallback cb;
                    {
                        std::lock_guard lock(mPacketRecordCallbackMutex);
                        cb = mPacketRecordCallback;
                    }
                    if (cb) {
                        // Decoding can consume recipe state required by write(). Prefer the original wire bytes.
                        if (!read.valid) {
                            read.bytes =
                                serializePacket(pkt, a, mMcDeleteFn.load(std::memory_order_acquire), &read.oversized);
                        }
                        if (read.oversized) {
                            warnOversizedPacket(packetId);
                        } else {
                            cb(ports::ObservedInboundPacket{
                                packetId,
                                std::move(read.bytes),
                                getPacketSerializationMode(pkt, a),
                            });
                        }
                    }
                }
            }
        }
    }

    forward();
}

void AndroidGameRuntime::onLrcCameraPosUpdater(void* lrc, void* camState) {
    DetourDepthGuard          depthGuard(mActiveDetours);
    auto                      orig    = reinterpret_cast<LrcCameraPosUpdaterFn>(loadOrigPtr(mOrigLrcCameraPosUpdater));
    AndroidGameAnchors const& anchors = mDetourAnchors;

    if (orig) {
        orig(lrc, camState);
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return;
    }

    bool                hasOverride = false;
    CameraOverrideState ov{};
    if (mCameraOverrideActive.load(std::memory_order_acquire)) {
        {
            std::lock_guard lock(mOverrideMutex);
            ov = mCameraOverride;
        }
        bool const poseFinite = std::isfinite(ov.x) && std::isfinite(ov.y) && std::isfinite(ov.z);
        if (ov.active && poseFinite) {
            hasOverride = true;
            if (isSanePtr(lrc)) {
                Vec3Data const pos{ov.x, ov.y, ov.z};
                uint32_t const n      = mCamDiagLrcCalls.fetch_add(1u, std::memory_order_relaxed) + 1u;
                bool const     logNow = n <= 3u || (n % 30u) == 0u;
                Vec3Data const before = (logNow && anchors.lrcCameraPosOff >= 0)
                                          ? readField<Vec3Data>(lrc, anchors.lrcCameraPosOff)
                                          : Vec3Data{};
                if (anchors.lrcCameraPosOff >= 0) {
                    writeField<Vec3Data>(lrc, anchors.lrcCameraPosOff, pos);
                }
                if (anchors.lrcCameraTargetPosOff >= 0) {
                    writeField<Vec3Data>(lrc, anchors.lrcCameraTargetPosOff, pos);
                }
                if (logNow) {
                    ports::logInfo(
                        "[CamDiag] lrc before=({:.2f},{:.2f},{:.2f}) after=({:.2f},{:.2f},{:.2f}) rot=skipped n={}",
                        before.x,
                        before.y,
                        before.z,
                        pos.x,
                        pos.y,
                        pos.z,
                        n
                    );
                }
            }
        }
    }

    if (!mCameraRenderEnabled.load(std::memory_order_acquire)) {
        return;
    }

    auto const  livePose    = readLivePose();
    float const lastFov     = mLastEffectiveFov.load(std::memory_order_acquire);
    float const fallbackFov = core::camera::sanitizeCameraFov(
        lastFov,
        core::camera::sanitizeCameraFov(livePose.fov, core::camera::kDefaultCameraFov)
    );

    keyframe::CameraRenderState state{
        livePose.x,
        livePose.y,
        livePose.z,
        livePose.yaw,
        livePose.pitch,
        0.0f,
        fallbackFov,
    };

    std::optional<core::replay::ReplaySampleTime> sampleTime;
    std::optional<keyframe::CameraRenderState>    sampledState;

    if (auto const ctx = keyframe::currentCameraTimelineRenderContext();
        ctx && ctx->sample && core::camera::isFiniteCameraState(ctx->sample->state)) {
        state        = ctx->sample->state;
        state.fov    = core::camera::clampRuntimeCameraFov(state.fov).value_or(state.fov);
        sampleTime   = ctx->time;
        sampledState = ctx->sample->state;
    } else if (hasOverride) {
        state.x     = ov.x;
        state.y     = ov.y;
        state.z     = ov.z;
        state.yaw   = ov.yaw;
        state.pitch = ov.pitch;
        state.roll  = 0.0f;
        state.fov   = core::camera::clampRuntimeCameraFov(ov.fov).value_or(fallbackFov);
    } else if (isSanePtr(lrc) && anchors.lrcCameraPosOff >= 0) {
        Vec3Data const eye = readField<Vec3Data>(lrc, anchors.lrcCameraPosOff);
        if (std::isfinite(eye.x) && std::isfinite(eye.y) && std::isfinite(eye.z)) {
            state.x = eye.x;
            state.y = eye.y;
            state.z = eye.z;
        }
    }

    if (core::camera::isFiniteCameraState(state)) {
        int const w = mViewportWidth.load(std::memory_order_acquire);
        int const h = mViewportHeight.load(std::memory_order_acquire);

        std::optional<core::camera::ViewProjection> vp;
        if (w > 0 && h > 0) {
            vp = core::camera::synthesizeViewProjection(state, static_cast<float>(w) / static_cast<float>(h));
        }

        std::lock_guard lock(mCameraProjectionMutex);
        mRendererCameraState = state;
        if (vp) {
            mProjectionQueue.publish(
                editor::graphics::RenderCameraProjection{
                    vp->viewProjection,
                    vp->nearClipW,
                    sampleTime,
                    sampledState,
                }
            );
            mProjectionQueue.enqueueFrame();
        }
    }
}

float AndroidGameRuntime::onLrpGetFov(void* lrp, float alpha, bool applyEffects) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto        orig   = reinterpret_cast<LrpGetFovFn>(loadOrigPtr(mOrigLrpGetFov));
    float const native = orig ? orig(lrp, alpha, applyEffects) : core::camera::kDefaultCameraFov;
    if (!applyEffects) {
        return native;
    }

    float effective = native;
    if (!mStopping.load(std::memory_order_acquire) && mCameraRenderEnabled.load(std::memory_order_acquire)) {
        bool overridden = false;
        if (auto const ctx = keyframe::currentCameraTimelineRenderContext();
            ctx && ctx->sample && core::camera::isFiniteCameraState(ctx->sample->state)) {
            if (auto const clampedFov = core::camera::clampRuntimeCameraFov(ctx->sample->state.fov)) {
                effective  = *clampedFov;
                overridden = true;
            }
        }
        if (!overridden && mCameraOverrideActive.load(std::memory_order_acquire)) {
            CameraOverrideState ov{};
            {
                std::lock_guard lock(mOverrideMutex);
                ov = mCameraOverride;
            }
            if (ov.active) {
                if (auto const clampedFov = core::camera::clampRuntimeCameraFov(ov.fov)) {
                    effective = *clampedFov;
                }
            }
        }
    }

    if (core::camera::isValidCameraFov(effective)) {
        mLastEffectiveFov.store(effective, std::memory_order_release);
    }
    return effective;
}

float AndroidGameRuntime::onDimensionGetTimeOfDay(void* dim, int32_t time, float alpha) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<DimensionGetTimeOfDayFn>(loadOrigPtr(mOrigDimensionGetTimeOfDay));
    if (!mStopping.load(std::memory_order_acquire)) {
        int   whole = time;
        float frac  = alpha;
        if (visuals::resolveReplayTimeOfDay(whole, frac)) {
            return orig ? orig(dim, whole, frac) : 0.0f;
        }
    }
    return orig ? orig(dim, time, alpha) : 0.0f;
}

void AndroidGameRuntime::onLrpTickRain(void* lrp) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && visuals::isReplayWorldEnvActive()) {
        auto const mode = visuals::activeWeatherMode();
        if (mode == visuals::ReplayWeatherMode::Clear || mode == visuals::ReplayWeatherMode::Overcast) {
            return;
        }
    }

    auto orig = reinterpret_cast<LrpTickRainFn>(loadOrigPtr(mOrigLrpTickRain));
    if (orig) orig(lrp);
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
    return enabled == enable;
}

bool AndroidGameRuntime::installContainerKeepOpenLocked() {
    if (isContainerKeepOpenInstalled()) return true;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire) || !mHookOwner)
        return false;
    auto const& vas = mDetourAnchors.containerIsStillValidVas;
    if (vas.empty() || vas.size() > kMaxContainerKeepOpenHooks) {
        ports::logWarn("AndroidGameRuntime: unsupported container keep-open target count {}", vas.size());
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
                    ports::logInfo("AndroidGameRuntime: hooked ActorRenderDispatcher::extractRenderTextObjects");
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

AndroidGameRuntime::RawOpaqueVector AndroidGameRuntime::onExtractRenderTextObjects(
    void*       self,
    void*       font,
    void*       tessellator,
    void*       actor,
    void const* str,
    RawVec3     camTargetPos,
    float       a,
    RawColor    color
) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && mHudVisibilityEnabled.load(std::memory_order_acquire)
        && actor != nullptr) {
        uintptr_t const vptr = mc::stripTag(*reinterpret_cast<uintptr_t const*>(actor));
        bool const      isPlayer =
            (vptr != 0)
            && ((mDetourAnchors.vtableLocalPlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtableLocalPlayer))
                || (mDetourAnchors.vtableRemotePlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtableRemotePlayer))
                || (mDetourAnchors.vtablePlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtablePlayer)));
        if (visuals::isNameTagHiddenNow(isPlayer)) {
            return {};
        }
    }

    auto orig = reinterpret_cast<ExtractRenderTextObjectsFn>(loadOrigPtr(mOrigExtractRenderTextObjects));
    if (orig) {
        return orig(self, font, tessellator, actor, str, camTargetPos, a, color);
    }
    return {};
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
        if (!mParticleEngineTickHooked.load(std::memory_order_acquire) && anchorsCopy.particleEngineTickVa != 0
            && anchorsCopy.particleEngineInitializedOff >= 0 && anchorsCopy.particleEngineLastTickTimeOff >= 0) {
            if (!installDetour(
                    anchorsCopy.particleEngineTickVa,
                    anchorsCopy,
                    hookEntry<&particleEngineTickDetour>(),
                    mOrigParticleEngineTick,
                    mHookOwner->particleEngineTickHook,
                    mParticleEngineTickHooked,
                    "ParticleSystemEngine::tick"
                )) {
                ports::logWarn("Export timing of particle systems is unavailable; they follow the wall clock");
            }
        }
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
                ports::logWarn("Export timing of interface animations is unavailable; they follow the wall clock");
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
    ports::logDebug(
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
        mHookOwner->particleEngineTickHook.reset();
    }
#endif
    mScreenViewRenderHooked.store(false, std::memory_order_release);
    mParticleEngineTickHooked.store(false, std::memory_order_release);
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
    if (!mStopping.load(std::memory_order_acquire) && engine != nullptr
        && mDetourAnchors.particleEngineInitializedOff >= 0 && mDetourAnchors.particleEngineLastTickTimeOff >= 0) {
        std::optional<std::chrono::nanoseconds> step;
        {
            std::lock_guard lock(mOfflineRenderTimeMutex);
            step = mOfflineRenderTimeState.takeRenderSceneStep();
        }
        uint8_t initialized = 0;
        std::memcpy(
            &initialized,
            reinterpret_cast<uint8_t const*>(engine) + mDetourAnchors.particleEngineInitializedOff,
            sizeof(initialized)
        );
        if (step && initialized != 0) {
            auto const tp = std::chrono::steady_clock::now() - *step;
            static_assert(sizeof(tp) == 8 && std::is_trivially_copyable_v<decltype(tp)>);
            std::memcpy(
                reinterpret_cast<uint8_t*>(engine) + mDetourAnchors.particleEngineLastTickTimeOff,
                &tp,
                sizeof(tp)
            );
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
        return true;
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    if (mSolidSkyHooked.load(std::memory_order_acquire)) {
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
        ports::logInfo("AndroidGameRuntime: hooked SceneClearPass::create, renderSky and renderClouds for solid sky");
        return true;
    }
    resetHooks();
    return false;
#else
    ports::logWarn("AndroidGameRuntime: solid sky hook unavailable without preloader hook backend");
    return false;
#endif
}

bool AndroidGameRuntime::isSolidSkyHooked() const noexcept { return mSolidSkyHooked.load(std::memory_order_acquire); }

void* AndroidGameRuntime::onSceneClearPassCreate(
    void*       graph,
    void const* name,
    void*       resource,
    void*       colorClear,
    void*       depthStencilClear
) {
    DetourDepthGuard depthGuard(mActiveDetours);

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
                             .cameraUnderLiquid  = false,
                });
                visuals::recordReplaySolidSkyEvaluation(res.apply, res.reason);
                if (res.apply) writeField<uint32_t>(colorClear, 8, visuals::solidSkyClearRgba());
            }
        }
    }

    auto orig = reinterpret_cast<SceneClearPassCreateFn>(loadOrigPtr(mOrigSceneClearPassCreate));
    return orig ? orig(graph, name, resource, colorClear, depthStencilClear) : nullptr;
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

bool AndroidGameRuntime::configureExportRenderSize(uint32_t width, uint32_t height) {
    int const limit = AndroidEglOverlay::instance().maxRenderTargetSize();
    if (width == 0u || height == 0u || width > 16384u || height > 16384u
        || (limit > 0 && std::max(width, height) > static_cast<uint32_t>(limit))) {
        ports::logWarn("AndroidGameRuntime: invalid export render size {}x{}", width, height);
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
            ports::logWarn("AndroidGameRuntime: offscreen export anchors or runtime not ready");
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
            ports::logWarn("AndroidGameRuntime: failed to hook RendererContextGL::submit");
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
            ports::logWarn("AndroidGameRuntime: failed to hook GlContext::resize");
            return false;
        }
#else
        ports::logWarn("AndroidGameRuntime: bgfx export resize hook unavailable without preloader hook backend");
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
        ports::logInfo(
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
            ports::logWarn("AndroidGameRuntime: offscreen target unavailable for {}x{}", targetW, targetH);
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
        ports::logInfo(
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

bool AndroidGameRuntime::hasSeekFreezeHooks() const noexcept {
    return !mStopping.load() && mDetourAnchors.hasSeekFreezeHooks();
}

bool AndroidGameRuntime::isSeekFreezeHooked() const noexcept {
    return mSeekFreezeHookEnabled.load() && mMcUpdateGraphicsHooked.load();
}

bool AndroidGameRuntime::isSeekDisplayFrozen() const noexcept {
    return isSeekFreezeHooked() && mSeekFreezeController.isDisplayFrozen();
}

void AndroidGameRuntime::setSeekFreezeCallbacks(SeekFreezeInputProvider provider, SeekFreezePumpCallback onSkipPump) {
    std::lock_guard lock(mSeekFreezeMutex);
    mSeekFreezeInputProvider = std::move(provider);
    mSeekFreezePump          = std::move(onSkipPump);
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

bool AndroidGameRuntime::setExportClockHooksEnabled(bool enable) {
    if (!enable) {
        endOfflineTickGate();
        std::lock_guard lock(mExportClockMutex);
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) {
            mHookOwner->gameRendererRenderCurrentFrameHook.reset();
            mHookOwner->clientInstanceOnTickHook.reset();
            mHookOwner->timerAdvanceTimeHook.reset();
        }
#endif
        mGameRendererRenderCurrentFrameHooked.store(false, std::memory_order_release);
        mClientInstanceOnTickHooked.store(false, std::memory_order_release);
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
        mHookOwner->gameRendererRenderCurrentFrameHook.reset();
        mHookOwner->clientInstanceOnTickHook.reset();
        mHookOwner->timerAdvanceTimeHook.reset();
        mGameRendererRenderCurrentFrameHooked.store(false, std::memory_order_release);
        mClientInstanceOnTickHooked.store(false, std::memory_order_release);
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
    bool const onTickOk = mClientInstanceOnTickHooked.load(std::memory_order_acquire)
                       || installDetour(
                              anchorsCopy.clientInstanceOnTickVa,
                              anchorsCopy,
                              hookEntry<&clientInstanceOnTickDetour>(),
                              mOrigClientInstanceOnTick,
                              mHookOwner->clientInstanceOnTickHook,
                              mClientInstanceOnTickHooked,
                              "ClientInstance::onTick"
                       );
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

    mExportClockHooked.store(timerOk && onTickOk && renderFrameOk, std::memory_order_release);
    bool const mgOk = syncMcUpdateGraphicsHookLocked() && mMcUpdateGraphicsHooked.load();
    if (mgOk && mExportClockHooked.load()) {
        ports::logInfo("AndroidGameRuntime: installed export clock/frame hooks");
        return true;
    }

    ports::logWarn(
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
    ports::logWarn("AndroidGameRuntime: export clock hooks unavailable without preloader hook backend");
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
        std::lock_guard lock(mOfflineTickGateMutex);
        hasPending = mOfflineTickGate.hasPending();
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

    if (disable) {
        bool const canCi = isCodePtrInImage(a.ciSetThrottlingVa, a) && a.ciThrottlingEnabledOff >= 0
                        && a.ciThrottlingTickFreqOff >= 0 && a.ciThrottlingRenderFreqOff >= 0;
        bool const canGr = isSanePtr(gr) && isCodePtrInImage(a.gameRendererSetLowFreqUIRenderVa, a)
                        && a.gameRendererLowFreqUIRenderOff >= 0;
        if (!canCi && !canGr) {
            return;
        }

        SavedExportThrottling saved{};
        saved.saved = true;
        if (canCi) {
            saved.ciSaved      = true;
            saved.ciEnabled    = readField<uint8_t>(ci, a.ciThrottlingEnabledOff);
            saved.ciTickFreq   = readField<int32_t>(ci, a.ciThrottlingTickFreqOff);
            saved.ciRenderFreq = readField<float>(ci, a.ciThrottlingRenderFreqOff);
            reinterpret_cast<CiSetThrottlingFn>(mc::stripTag(a.ciSetThrottlingVa))(ci, false, 0, 0.0f);
        }
        if (canGr) {
            saved.grSaved     = true;
            saved.grLowFreqUI = readField<uint8_t>(gr, a.gameRendererLowFreqUIRenderOff);
            reinterpret_cast<GameRendererSetLowFreqUIRenderFn>(mc::stripTag(a.gameRendererSetLowFreqUIRenderVa))(
                gr,
                false
            );
        }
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
    if (saved.grSaved && isSanePtr(gr) && isCodePtrInImage(a.gameRendererSetLowFreqUIRenderVa, a)) {
        reinterpret_cast<GameRendererSetLowFreqUIRenderFn>(mc::stripTag(a.gameRendererSetLowFreqUIRenderVa))(
            gr,
            saved.grLowFreqUI != 0
        );
        saved.grSaved = false;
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
        SeekFreezePumpCallback  pump;
        {
            std::lock_guard lock(mSeekFreezeMutex);
            provider = mSeekFreezeInputProvider;
            pump     = mSeekFreezePump;
        }
        auto const                         inputs = provider ? provider() : core::replay::SeekFreezeInputs{};
        core::replay::SeekFreezeStepResult step;
        {
            std::lock_guard lock(mSeekFreezeMutex);
            if (mSeekFreezeHookEnabled.load() && !mStopping.load()) {
                step = mSeekFreezeController.evaluateGraphicsUpdate(inputs, std::chrono::steady_clock::now());
            }
        }
        if (step.beganFreeze) ports::logInfo("AndroidGameRuntime: seek freeze begin");
        if (step.endedFreeze) {
            auto const& end = *step.endedFreeze;
            ports::logInfo(
                "AndroidGameRuntime: seek freeze end reason={} skipped={} duration={}ms",
                core::replay::seekFreezeEndReasonName(end.reason),
                end.skippedFrames,
                end.durationMs
            );
            if (end.reason == core::replay::SeekFreezeEndReason::Timeout) {
                ports::logWarn("AndroidGameRuntime: seek freeze timeout; resuming graphics");
            }
        }
        if (step.skipGraphicsUpdate) {
            if (pump) pump();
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
        orig(gr, partialTick);
    }
}

void AndroidGameRuntime::onClientInstanceOnTick(void* ci, int nTick, int maxTick) {
    DetourDepthGuard depthGuard(mActiveDetours);

    core::runtime::OfflineTickClaim claim{};
    if (!mStopping.load(std::memory_order_acquire)) {
        std::lock_guard lock(mOfflineTickGateMutex);
        claim = mOfflineTickGate.claim();
    }
    if (claim.controlled && !claim.token) {
        return;
    }

    std::function<int()> tickProvider;
    {
        std::lock_guard lock(mAppliedReplayTickProviderMutex);
        tickProvider = mAppliedReplayTickProvider;
    }
    int const tickBefore =
        tickProvider ? tickProvider() : static_cast<int>(mLevelTicks.load(std::memory_order_acquire));
    auto orig = reinterpret_cast<ClientInstanceOnTickFn>(loadOrigPtr(mOrigClientInstanceOnTick));
    if (orig) {
        orig(ci, nTick, maxTick);
    }

    if (claim.token) {
        int const tickAfter =
            tickProvider ? tickProvider() : static_cast<int>(mLevelTicks.load(std::memory_order_acquire));
        std::lock_guard lock(mOfflineTickGateMutex);
        (void)mOfflineTickGate.complete(*claim.token, tickBefore, tickAfter);
    }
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

void AndroidGameRuntime::clearReplayParticlesOnGameThread() noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return;
    }
    void* const ci = mClientInstance.load(std::memory_order_acquire);
    if (!isSanePtr(ci)) {
        return;
    }
    AndroidGameAnchors const& a  = mDetourAnchors;
    void* const               lr = getLevelRendererPtr(ci, a);
    if (!isSanePtr(lr)) {
        return;
    }
    if (a.lrParticleEngineOff >= 0 && isCodePtrInImage(a.particleEngineClearVa, a)) {
        void* const pe = readField<void*>(lr, a.lrParticleEngineOff);
        if (isSanePtr(pe)) {
            reinterpret_cast<ParticleClearFn>(mc::stripTag(a.particleEngineClearVa))(pe);
        }
    }
    if (a.lrParticleSystemEngineOff >= 0 && isCodePtrInImage(a.particleSystemEngineClearVa, a)) {
        void* const pse = readField<void*>(lr, a.lrParticleSystemEngineOff);
        if (isSanePtr(pse)) {
            reinterpret_cast<ParticleClearFn>(mc::stripTag(a.particleSystemEngineClearVa))(pse);
        }
    }
}

void AndroidGameRuntime::requestClearReplayParticles() {
    enqueueGameTask([this](void* /*ci*/) { clearReplayParticlesOnGameThread(); });
}

bool AndroidGameRuntime::setRenderChunkHooksEnabled(bool enable) {
    std::lock_guard lock(mRenderChunkMutex);
    if (!enable) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) {
            mHookOwner->renderChunkEndRebuildHook.reset();
        }
#endif
        mRenderChunkHooked.store(false, std::memory_order_release);
        return true;
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    if (mRenderChunkHooked.load(std::memory_order_acquire)) {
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

    if (installDetour(
            anchorsCopy.renderChunkEndRebuildVa,
            anchorsCopy,
            hookEntry<&renderChunkEndRebuildDetour>(),
            mOrigRenderChunkEndRebuild,
            mHookOwner->renderChunkEndRebuildHook,
            mRenderChunkHooked,
            "RenderChunkShared::endRebuild"
        )) {
        ports::logInfo("AndroidGameRuntime: hooked RenderChunkShared::endRebuild");
        return true;
    }
    return false;
#else
    ports::logWarn("AndroidGameRuntime: RenderChunk hooks unavailable without preloader hook backend");
    return false;
#endif
}

bool AndroidGameRuntime::isRenderChunkHooksInstalled() const noexcept {
    return mRenderChunkHooked.load(std::memory_order_acquire);
}

uint64_t AndroidGameRuntime::renderChunkRebuildCount() const noexcept {
    return mRenderChunkRebuildCount.load(std::memory_order_acquire);
}

void AndroidGameRuntime::clearRenderChunkMeshData(void* renderChunkShared) const noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(renderChunkShared)) {
        return;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.renderChunkClearMeshDataVa, a)) {
        return;
    }
    reinterpret_cast<RenderChunkVoidFn>(mc::stripTag(a.renderChunkClearMeshDataVa))(renderChunkShared);
}

void AndroidGameRuntime::resetRenderChunkGeometry(void* renderChunkGeometry) const noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(renderChunkGeometry)) {
        return;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.renderChunkGeometryResetVa, a)) {
        return;
    }
    reinterpret_cast<RenderChunkVoidFn>(mc::stripTag(a.renderChunkGeometryResetVa))(renderChunkGeometry);
}

uintptr_t AndroidGameRuntime::onRenderChunkEndRebuild(
    void*     renderChunkShared,
    uintptr_t a1,
    uintptr_t a2,
    uintptr_t a3,
    uintptr_t a4,
    uintptr_t a5,
    uintptr_t a6,
    uintptr_t a7
) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto            orig = reinterpret_cast<RenderChunkEndRebuildFn>(loadOrigPtr(mOrigRenderChunkEndRebuild));
    uintptr_t const ret  = orig ? orig(renderChunkShared, a1, a2, a3, a4, a5, a6, a7) : 0;
    if (!mStopping.load(std::memory_order_acquire)) {
        mRenderChunkRebuildCount.fetch_add(1u, std::memory_order_relaxed);
    }
    return ret;
}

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
    bool const loaded = orig(ssf, corePath, data, size);
    if (loaded && data && size && size <= 16u * 1024u * 1024u && isSanePtr(corePath)
        && !mStopping.load(std::memory_order_acquire) && !mReplayIsolationActive.load(std::memory_order_acquire)) {
        try {
            MemorySoundRecordCallback cb;
            {
                std::lock_guard lock(mMemorySoundRecordMutex);
                cb = mMemorySoundRecordCallback;
            }
            // Core::Path begins with the native libc++ string.
            if (cb) cb(*static_cast<std::string const*>(corePath), data, static_cast<size_t>(size));
        } catch (...) {
            ports::logWarn("AndroidGameRuntime: memory sound recording callback failed");
        }
    }
    return loaded;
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
        ports::logInfo("AndroidGameRuntime: installed SoundSystemFMOD NRT hooks");
        return true;
    }

    ports::logWarn(
        "AndroidGameRuntime: FMOD NRT hooks incomplete (update={}, updateThunk={}, streamPause={}); rolling back",
        updateOk,
        thunkOk,
        streamPauseOk
    );
    rollback();
    return false;
#else
    ports::logWarn("AndroidGameRuntime: FMOD NRT hooks unavailable without preloader hook backend");
    return false;
#endif
}

bool AndroidGameRuntime::isFmodNrtHooksInstalled() const noexcept {
    return mFmodNrtHooked.load(std::memory_order_acquire);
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

bool AndroidGameRuntime::setEntityRenderHooksEnabled(bool enable) {
    std::lock_guard lock(mEntityRenderMutex);
    if (enable && isSubjectHidingInstalled()) return true;
    // Revoke publication before removing any hook, including on a failed re-install.
    mEntityRenderHooked.store(false, std::memory_order_release);
    setExportSubjectHidden(false);
    if (!enable) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) {
            mHookOwner->actorRenderDispatcherRender3Hook.reset();
            mHookOwner->actorRenderDispatcherRender5Hook.reset();
            mHookOwner->actorRenderDispatcherRender6Hook.reset();
        }
#endif
        mEntityRender3Hooked.store(false, std::memory_order_release);
        mEntityRender5Hooked.store(false, std::memory_order_release);
        mEntityRender6Hooked.store(false, std::memory_order_release);
        return true;
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return false;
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
        mHookOwner->actorRenderDispatcherRender3Hook.reset();
        mHookOwner->actorRenderDispatcherRender5Hook.reset();
        mHookOwner->actorRenderDispatcherRender6Hook.reset();
        mEntityRender3Hooked.store(false, std::memory_order_release);
        mEntityRender5Hooked.store(false, std::memory_order_release);
        mEntityRender6Hooked.store(false, std::memory_order_release);
        mEntityRenderHooked.store(false, std::memory_order_release);
    };

    bool const render6Ok = mEntityRender6Hooked.load(std::memory_order_acquire)
                        || installDetour(
                               anchorsCopy.actorRenderDispatcherRender6Va,
                               anchorsCopy,
                               hookEntry<&actorRenderDispatcherRender6Detour>(),
                               mOrigActorRenderDispatcherRender6,
                               mHookOwner->actorRenderDispatcherRender6Hook,
                               mEntityRender6Hooked,
                               "ActorRenderDispatcher::render6"
                        );
    bool const render5Ok = mEntityRender5Hooked.load(std::memory_order_acquire)
                        || installDetour(
                               anchorsCopy.actorRenderDispatcherRender5Va,
                               anchorsCopy,
                               hookEntry<&actorRenderDispatcherRender5Detour>(),
                               mOrigActorRenderDispatcherRender5,
                               mHookOwner->actorRenderDispatcherRender5Hook,
                               mEntityRender5Hooked,
                               "ActorRenderDispatcher::render5"
                        );
    bool const render3Ok = mEntityRender3Hooked.load(std::memory_order_acquire)
                        || installDetour(
                               anchorsCopy.actorRenderDispatcherRender3Va,
                               anchorsCopy,
                               hookEntry<&actorRenderDispatcherRender3Detour>(),
                               mOrigActorRenderDispatcherRender3,
                               mHookOwner->actorRenderDispatcherRender3Hook,
                               mEntityRender3Hooked,
                               "ActorRenderDispatcher::render3"
                        );

    if (render6Ok && render5Ok && render3Ok && !mStopping.load(std::memory_order_acquire)) {
        mEntityRenderHooked.store(true, std::memory_order_release);
        ports::logInfo("AndroidGameRuntime: installed ActorRenderDispatcher entity visibility hooks");
        return true;
    }

    ports::logWarn(
        "AndroidGameRuntime: entity render hooks incomplete (render6={}, render5={}, render3={}); rolling back",
        render6Ok,
        render5Ok,
        render3Ok
    );
    rollback();
    return false;
#else
    ports::logWarn("AndroidGameRuntime: entity render hooks unavailable without preloader hook backend");
    return false;
#endif
}

bool AndroidGameRuntime::isEntityRenderHooksInstalled() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mEntityRenderHooked.load(std::memory_order_acquire)
        && mEntityRender3Hooked.load(std::memory_order_acquire) && mEntityRender5Hooked.load(std::memory_order_acquire)
        && mEntityRender6Hooked.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isSubjectHidingInstalled() const noexcept { return isEntityRenderHooksInstalled(); }

void AndroidGameRuntime::setExportSubjectProvider(std::function<std::optional<int64_t>()> provider) {
    std::unique_lock lock(mEntityVisibilityMutex);
    mExportSubjectProvider = std::move(provider);
    mExportHiddenRuntimeId.store(0, std::memory_order_release);
    mExportHiddenUniqueId.store(0, std::memory_order_release);
}

void AndroidGameRuntime::setExportSubjectHidden(bool hidden) {
    std::function<std::optional<int64_t>()> provider;
    if (hidden && isSubjectHidingInstalled()) {
        std::shared_lock lock(mEntityVisibilityMutex);
        provider = mExportSubjectProvider;
    }
    // Never call into the session under a render lock. A shot may change on consecutive hidden frames.
    auto const id       = provider ? provider().value_or(0) : 0;
    bool const recorded = id == core::protocol::kRecordedPlayerUniqueId;
    {
        std::unique_lock lock(mEntityVisibilityMutex);
        if (!hidden || !id || !mExportSubjectProvider || !isSubjectHidingInstalled()) {
            mExportHiddenRuntimeId.store(0, std::memory_order_release);
            mExportHiddenUniqueId.store(0, std::memory_order_release);
            return;
        }
        mExportHiddenRuntimeId.store(
            recorded ? core::protocol::kRecordedPlayerRuntimeId : 0,
            std::memory_order_release
        );
        mExportHiddenUniqueId.store(id, std::memory_order_release);
    }
    if (recorded) return;

    // Session IDs are unique IDs, not runtime IDs. Keep the unique ID usable for the very first
    // render while a request from the EGL thread is waiting for the next client update.
    auto resolve = [this, id](void*) {
        if (!isSubjectHidingInstalled() || mExportHiddenUniqueId.load() != id) return;
        auto* const level = mClientLevel.load(std::memory_order_acquire);
        if (!isSanePtr(level)) return;
        auto const& a  = mDetourAnchors;
        auto const  fn = resolveInstanceVtableFn(level, a.levelFetchEntitySlot, a.levelFetchEntityVa, a);
        if (!fn) return;
        using FetchEntity = void* (*)(void*, int64_t, bool);
        auto* const actor = reinterpret_cast<FetchEntity>(fn)(level, id, false);
        if (!isSanePtr(actor)) return;
        auto const runtimeId =
            probeEnttActorComponent<uint64_t>(mc::stripTag(reinterpret_cast<uintptr_t>(actor)), kRuntimeIdComponentId);
        std::unique_lock lock(mEntityVisibilityMutex);
        if (isSubjectHidingInstalled() && mExportHiddenUniqueId.load() == id)
            mExportHiddenRuntimeId.store(runtimeId.value_or(0));
    };
    if (isOnGameThread()) resolve(nullptr);
    else enqueueGameTask(std::move(resolve));
}

void AndroidGameRuntime::setEntityVisibility(core::replay::EntityVisibilityState state) {
    bool const filtersActors = core::replay::filtersAnyActor(state);
    bool const hideParticles = state.hideParticles;
    if (!filtersActors && !hideParticles) {
        clearEntityVisibility();
        return;
    }
    {
        std::unique_lock lock(mEntityVisibilityMutex);
        mEntityVisibility = std::move(state);
    }
    mEntityVisibilityFiltersActors.store(filtersActors, std::memory_order_release);
    mEntityVisibilityHideParticles.store(hideParticles, std::memory_order_release);
}

void AndroidGameRuntime::clearEntityVisibility() {
    mEntityVisibilityFiltersActors.store(false, std::memory_order_release);
    mEntityVisibilityHideParticles.store(false, std::memory_order_release);
    std::unique_lock lock(mEntityVisibilityMutex);
    mEntityVisibility = {};
}

bool AndroidGameRuntime::areReplayParticlesHidden() const noexcept {
    return mEntityVisibilityHideParticles.load(std::memory_order_acquire) && visuals::isReplayHudContextActive();
}

void* AndroidGameRuntime::getActorSpatialNetworkData(void const* actor) const noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(actor)) {
        return nullptr;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.actorGetSpatialNetworkDataVa, a)) {
        return nullptr;
    }
    void* const data =
        reinterpret_cast<ActorGetSpatialNetworkDataFn>(mc::stripTag(a.actorGetSpatialNetworkDataVa))(actor);
    return isSanePtr(data) ? data : nullptr;
}

bool AndroidGameRuntime::isSpectatorPlayer(uintptr_t actorAddr) const noexcept {
    auto const gameType = probeEnttActorComponent<int32_t>(actorAddr, kActorGameTypeComponentId);
    return gameType && *gameType == kGameTypeSpectator;
}

bool AndroidGameRuntime::isActorFilteredOut(void const* actor) const noexcept {
    if (!isSanePtr(actor)) return false;
    bool const exportHidden = mExportHiddenUniqueId.load(std::memory_order_acquire) != 0;
    if (!exportHidden && !mEntityVisibilityFiltersActors.load(std::memory_order_acquire)) {
        return false;
    }
    bool const hudActive = visuals::isReplayHudContextActive();
    if (!exportHidden && !hudActive) {
        return false;
    }

    uintptr_t const actorAddr = mc::stripTag(reinterpret_cast<uintptr_t>(actor));
    uintptr_t       vptr      = 0;
    if (!readProcessMemory(actorAddr, sizeof(vptr), &vptr)) {
        return false;
    }
    vptr = mc::stripTag(vptr);
    if (mDetourAnchors.vtableLocalPlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtableLocalPlayer)) {
        return false;
    }

    bool const isPlayer =
        (vptr != 0)
        && ((mDetourAnchors.vtableRemotePlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtableRemotePlayer))
            || (mDetourAnchors.vtablePlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtablePlayer)));

    std::shared_lock       lock(mEntityVisibilityMutex);
    std::optional<int64_t> uniqueId;
    if (auto const id = mExportHiddenUniqueId.load(); id != 0 && isSubjectHidingInstalled()) {
        auto const runtimeId = mExportHiddenRuntimeId.load();
        if (runtimeId && probeEnttActorComponent<uint64_t>(actorAddr, kRuntimeIdComponentId) == runtimeId) return true;
        uniqueId = probeEnttActorComponent<int64_t>(actorAddr, kActorUniqueIdComponentId);
        if (uniqueId == id) return true;
    }
    if (!hudActive || !mEntityVisibilityFiltersActors.load(std::memory_order_acquire)) {
        return false;
    }
    auto const& s = mEntityVisibility;

    if (!s.hiddenUniqueIds.empty()) {
        if (!uniqueId) uniqueId = probeEnttActorComponent<int64_t>(actorAddr, kActorUniqueIdComponentId);
        if (core::replay::isEntityFilteredOut(s, false, false, uniqueId, std::nullopt, std::nullopt)) {
            return true;
        }
    }

    if (isPlayer) {
        bool const isSpectator = s.hideSpectators && !s.hidePlayers && isSpectatorPlayer(actorAddr);
        return core::replay::isEntityFilteredOut(s, true, isSpectator, uniqueId, std::nullopt, std::nullopt);
    }

    if (!s.hideItemDrops && !s.hideXpOrbs && !s.hideProjectiles && !s.hideHostileMobs && !s.hidePassiveMobs
        && !s.hideOtherEntities) {
        return false;
    }

    auto const typeOpt = probeEnttActorComponent<uint32_t>(actorAddr, kActorTypeComponentId);
    if (!typeOpt) {
        return false;
    }

    std::optional<uint32_t> categoriesOpt;
    if (mDetourAnchors.actorCategoriesOff >= 0) {
        uint32_t categories = 0;
        if (readProcessMemory(
                actorAddr + static_cast<uintptr_t>(mDetourAnchors.actorCategoriesOff),
                sizeof(categories),
                &categories
            )) {
            categoriesOpt = categories;
        }
    }
    return core::replay::isEntityFilteredOut(s, false, false, uniqueId, typeOpt, categoriesOpt);
}

void AndroidGameRuntime::onActorRenderDispatcherRender6(
    void*       self,
    void*       ctx,
    void*       actor,
    void const* cameraTargetPos,
    void const* pos,
    void const* rot,
    bool        ignoreLighting
) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && isActorFilteredOut(actor)) {
        return;
    }

    auto orig = reinterpret_cast<ActorRenderDispatcherRender6Fn>(loadOrigPtr(mOrigActorRenderDispatcherRender6));
    if (orig) {
        orig(self, ctx, actor, cameraTargetPos, pos, rot, ignoreLighting);
    }
}

void AndroidGameRuntime::onActorRenderDispatcherRender5(
    void*       self,
    void*       ctx,
    void*       actor,
    void const* pos,
    void const* rot,
    bool        ignoreLighting
) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && isActorFilteredOut(actor)) {
        return;
    }

    auto orig = reinterpret_cast<ActorRenderDispatcherRender5Fn>(loadOrigPtr(mOrigActorRenderDispatcherRender5));
    if (orig) {
        orig(self, ctx, actor, pos, rot, ignoreLighting);
    }
}

void AndroidGameRuntime::onActorRenderDispatcherRender3(void* self, void* ctx, void* actor, bool ignoreLighting) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && isActorFilteredOut(actor)) {
        return;
    }

    auto orig = reinterpret_cast<ActorRenderDispatcherRender3Fn>(loadOrigPtr(mOrigActorRenderDispatcherRender3));
    if (orig) {
        orig(self, ctx, actor, ignoreLighting);
    }
}

bool AndroidGameRuntime::hasSubChunkDirectHooks() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mDetourAnchors.hasSubChunkDirectHooks();
}

int32_t AndroidGameRuntime::subChunkStride() const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return -1;
    }
    return mDetourAnchors.subChunkStride;
}

bool AndroidGameRuntime::resetSubChunkLights(void* subChunk, bool resetBlockLight, bool resetSkyLight) const noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(subChunk)) {
        return false;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.subChunkResetLightsVa, a)) {
        return false;
    }
    reinterpret_cast<SubChunkResetLightsFn>(mc::stripTag(a.subChunkResetLightsVa))(
        subChunk,
        resetBlockLight,
        resetSkyLight
    );
    return true;
}

bool AndroidGameRuntime::resetSubChunk(
    void*       subChunk,
    void const* block,
    bool        resetBlockLight,
    bool        resetSkyLight
) const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    return subChunkBlockResetImpl(a.subChunkResetVa, a, subChunk, block, resetBlockLight, resetSkyLight);
}

bool AndroidGameRuntime::setSubChunkBlocksToUniform(
    void*       subChunk,
    void const* block,
    bool        resetBlockLight,
    bool        resetSkyLight
) const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    return subChunkBlockResetImpl(a.subChunkSetBlocksToUniformVa, a, subChunk, block, resetBlockLight, resetSkyLight);
}

void* AndroidGameRuntime::getLevelChunkSubChunk(void* levelChunk, int16_t absY) const noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(levelChunk)) {
        return nullptr;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.levelChunkGetSubChunkVa, a)) {
        return nullptr;
    }
    void* const sc =
        reinterpret_cast<LevelChunkGetSubChunkFn>(mc::stripTag(a.levelChunkGetSubChunkVa))(levelChunk, absY);
    return isSanePtr(sc) ? sc : nullptr;
}

uintptr_t AndroidGameRuntime::levelChunkDeserializeSubChunkFn() const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return 0;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    return isCodePtrInImage(a.levelChunkDeserializeSubChunkVa, a) ? mc::stripTag(a.levelChunkDeserializeSubChunkVa) : 0;
}

uintptr_t AndroidGameRuntime::levelChunkDeserializeBiomesFn() const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return 0;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    return isCodePtrInImage(a.levelChunkDeserializeBiomesVa, a) ? mc::stripTag(a.levelChunkDeserializeBiomesVa) : 0;
}

uintptr_t AndroidGameRuntime::levelChunkDeserializeBorderBlocksFn() const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return 0;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    return isCodePtrInImage(a.levelChunkDeserializeBorderBlocksVa, a)
             ? mc::stripTag(a.levelChunkDeserializeBorderBlocksVa)
             : 0;
}

bool AndroidGameRuntime::hasResourcePackRepoHooks() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mDetourAnchors.hasResourcePackRepoHooks()
        && canVerifyReplayPacks(mDetourAnchors);
}

bool AndroidGameRuntime::areResourcePacksReady() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mUpdateHooked.load(std::memory_order_acquire)
        && mResourcePackRepoReady.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isPackEmbeddingReady() const noexcept {
    return areResourcePacksReady() && isPacketCaptureReady();
}

void* AndroidGameRuntime::getResourcePackRepositoryOnGameThread() const noexcept {
    if (!isOnGameThread() || !hasResourcePackRepoHooks()) {
        return nullptr;
    }
    void* const ci = mClientInstance.load(std::memory_order_acquire);
    if (!isSanePtr(ci)) {
        return nullptr;
    }
    AndroidGameAnchors const& a     = mDetourAnchors;
    auto const                ready = [&a](void* rpr) {
        return resolveRprVtableFn(rpr, a.rprRefreshPacksSlot, a.rprRefreshPacksVa, a)
            && resolveRprVtableFn(rpr, a.rprAddWorldPackSourceSlot, a.rprAddWorldPackSourceVa, a)
            && resolveRprVtableFn(rpr, a.rprAddWorldResourcePacksSlot, a.rprAddWorldResourcePacksVa, a)
            && resolveRprVtableFn(rpr, a.rprRemovePacksLoadedFromWorldSlot, a.rprRemovePacksLoadedFromWorldVa, a)
            && resolveRprVtableFn(rpr, a.rprIsResourcePackLoadedSlot, a.rprIsResourcePackLoadedVa, a);
    };
    // The CI repository getter dereferences MinecraftGame without checking it during transitions.
    auto const  getGame = resolveInstanceVtableFn(ci, a.ciGetMinecraftGameSlot, a.ciGetMinecraftGameVa, a);
    void* const mg      = getGame ? reinterpret_cast<CiPtrFn>(getGame)(ci) : getMinecraftGamePtr(ci, a);
    if (!isSanePtr(mg)) return nullptr;
    if (isCodePtrInImage(a.ciGetResourcePackRepoVa, a)) {
        void* const rpr = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetResourcePackRepoVa))(ci);
        if (ready(rpr)) {
            return rpr;
        }
    }
    if (a.mgResourcePackRepoOff >= 0) {
        void* const rpr = readField<void*>(mg, a.mgResourcePackRepoOff);
        if (ready(rpr)) return rpr;
    }
    if (isCodePtrInImage(a.mgGetResourcePackRepoVa, a)) {
        void* const rpr = reinterpret_cast<MgPtrFn>(mc::stripTag(a.mgGetResourcePackRepoVa))(mg);
        if (ready(rpr)) return rpr;
    }
    return nullptr;
}

bool AndroidGameRuntime::refreshResourcePacksOnGameThread() const noexcept {
    void* const rpr = getResourcePackRepositoryOnGameThread();
    if (!isSanePtr(rpr)) {
        return false;
    }
    AndroidGameAnchors const& a  = mDetourAnchors;
    uintptr_t const           fn = resolveRprVtableFn(rpr, a.rprRefreshPacksSlot, a.rprRefreshPacksVa, a);
    if (fn == 0) {
        return false;
    }
    reinterpret_cast<RprVoidFn>(fn)(rpr);
    return true;
}

bool AndroidGameRuntime::applyWorldResourcePacksOnGameThread(
    std::string_view worldPath,
    bool             refreshPacks
) const noexcept {
    if (worldPath.empty()) {
        return false;
    }
    void* const rpr = getResourcePackRepositoryOnGameThread();
    if (!isSanePtr(rpr)) {
        return false;
    }
    AndroidGameAnchors const& a  = mDetourAnchors;
    uintptr_t const           fn = resolveRprVtableFn(
        rpr,
        refreshPacks ? a.rprAddWorldResourcePacksSlot : a.rprAddWorldPackSourceSlot,
        refreshPacks ? a.rprAddWorldResourcePacksVa : a.rprAddWorldPackSourceVa,
        a
    );
    if (fn == 0) {
        return false;
    }

    // Both add calls return void. Require a transition to our exact source on the same live repository.
    auto const* currentPath = static_cast<char const*>(rpr) + a.rprCurrentWorldPathOff;
    if (viewMcLibcxxString(currentPath) == worldPath) return false;
    McLibcxxString rawPath{};
    std::string    ownedPath;
    if (worldPath.size() <= 22u) {
        auto* bytes = reinterpret_cast<uint8_t*>(&rawPath);
        bytes[0]    = static_cast<uint8_t>(worldPath.size() << 1u);
        std::memcpy(bytes + 1, worldPath.data(), worldPath.size());
        bytes[1u + worldPath.size()] = '\0';
    } else {
        // Read-only long-mode libc++ string view: addWorldPackSource copies the path.
        ownedPath.assign(worldPath);
        rawPath.words[0] = static_cast<uint64_t>((ownedPath.size() + 1u) | 1ULL);
        rawPath.words[1] = static_cast<uint64_t>(ownedPath.size());
        rawPath.words[2] = reinterpret_cast<uint64_t>(ownedPath.c_str());
    }
    reinterpret_cast<RprPathFn>(fn)(rpr, &rawPath);
    return getResourcePackRepositoryOnGameThread() == rpr && viewMcLibcxxString(currentPath) == worldPath;
}

bool AndroidGameRuntime::addWorldPackSourceOnGameThread(std::string_view worldPath) const noexcept {
    return applyWorldResourcePacksOnGameThread(worldPath, false);
}

bool AndroidGameRuntime::addWorldResourcePacksOnGameThread(std::string_view worldPath) const noexcept {
    return applyWorldResourcePacksOnGameThread(worldPath, true);
}

bool AndroidGameRuntime::removePacksLoadedFromWorldOnGameThread(std::string_view worldPath) const noexcept {
    void* const rpr = getResourcePackRepositoryOnGameThread();
    if (!isSanePtr(rpr)) {
        return false;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    uintptr_t const           fn =
        resolveRprVtableFn(rpr, a.rprRemovePacksLoadedFromWorldSlot, a.rprRemovePacksLoadedFromWorldVa, a);
    if (fn == 0 || a.rprCurrentWorldPathOff < 0) {
        return false;
    }
    // The native call returns void. Only remove our source and confirm that the same repository dropped it.
    auto const* currentPath = static_cast<char const*>(rpr) + a.rprCurrentWorldPathOff;
    auto const  current     = viewMcLibcxxString(currentPath);
    if (!current.empty() && current != worldPath) return false;
    // An earlier remove may have cleared the native path before verification became available.
    if (current.empty()) {
        if (!mPackOwnership) return false;
        if (repositoryMatchesReplayPacks(rpr, a, mPackOwnership->identities, false)) return true;
    }
    reinterpret_cast<RprVoidFn>(fn)(rpr);
    return getResourcePackRepositoryOnGameThread() == rpr && viewMcLibcxxString(currentPath).empty()
        && (!mPackOwnership || repositoryMatchesReplayPacks(rpr, a, mPackOwnership->identities, false));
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

bool AndroidGameRuntime::mountReplayResourcePacks(std::filesystem::path const& replayFile) {
    if (!areResourcePacksReady()) {
        return false;
    }
    auto* const host = ports::tryPlatformHost();
    if (!host) {
        return false;
    }
    std::filesystem::path const dataDir = host->dataDir();
    if (dataDir.empty()) {
        return false;
    }
    std::filesystem::path const sharedTempDir = dataDir / "temp";

    // Serialize the entire replacement, but never block the game thread behind a pending game task.
    std::unique_lock lock(mResourcePackMutex, std::try_to_lock);
    if (!lock || !areResourcePacksReady() || !unmountReplayResourcePacksLocked()) return false;

    std::optional<core::io::packs::PreparedPackMount> mounted;
    auto                                              ownership = std::make_unique<PackOwnership>();
    auto&                                             expected  = ownership->identities;
    try {
        mounted = core::io::packs::prepareReplayPackMount(replayFile, sharedTempDir);
        if (mounted && !collectReplayPackIdentities(*mounted, expected)) {
            throw std::runtime_error("embedded pack identities do not match the staged manifests");
        }
    } catch (std::exception const& ex) {
        ports::logWarn("AndroidGameRuntime: failed to prepare replay resource packs: {}", ex.what());
        if (mounted) {
            std::error_code ec;
            std::filesystem::remove_all(mounted->mountDir, ec);
        }
        return false;
    }
    if (!mounted) {
        return false;
    }

    if (!prepareWorldPackDir(mounted->mountDir, mounted->embeddedDir)) {
        ports::logWarn("AndroidGameRuntime: failed to map replay resource_packs directory");
        core::io::packs::releaseReplayPackMount(mounted->mountDir, sharedTempDir);
        return false;
    }

    std::string const worldPath   = core::util::pathToUtf8(mounted->mountDir);
    bool              sourceAdded = false;
    bool const        added       = runOnGameThreadSync([this, &sourceAdded, &expected, worldPath]() {
        sourceAdded = addWorldResourcePacksOnGameThread(worldPath); // Includes the native refresh.
        return sourceAdded
            && repositoryMatchesReplayPacks(getResourcePackRepositoryOnGameThread(), mDetourAnchors, expected, true);
    });

    if (!sourceAdded) {
        restoreWorldPackDir(mounted->mountDir);
        core::io::packs::releaseReplayPackMount(mounted->mountDir, sharedTempDir);
        return false;
    }

    mPackOwnership           = std::move(ownership);
    mActivePackMountDir      = mounted->mountDir;
    mActivePackSharedTempDir = sharedTempDir;
    if (!added) {
        ports::logWarn("AndroidGameRuntime: repository did not accept all embedded replay resource packs");
        if (!unmountReplayResourcePacksLocked()) {
            ports::logWarn("AndroidGameRuntime: pack rollback unconfirmed; retaining mount for retry");
        }
        return false;
    }
    ports::logInfo(
        "AndroidGameRuntime: mounted {} replay resource packs ({} files{})",
        mounted->mountedFolders,
        mounted->files,
        mounted->fromCache ? ", cached" : ""
    );
    return true;
}

bool AndroidGameRuntime::unmountReplayResourcePacks() {
    std::unique_lock lock(mResourcePackMutex, std::try_to_lock);
    return lock && unmountReplayResourcePacksLocked();
}

bool AndroidGameRuntime::unmountReplayResourcePacksLocked() {
    if (mActivePackMountDir.empty() && !mPackOwnership) return true;

    auto const worldPath = core::util::pathToUtf8(mActivePackMountDir);
    if (!runOnGameThreadSync([this, worldPath]() { return removePacksLoadedFromWorldOnGameThread(worldPath); })) {
        return false;
    }

    mPackOwnership.reset();
    auto mountDir      = std::move(mActivePackMountDir);
    auto sharedTempDir = std::move(mActivePackSharedTempDir);
    mActivePackMountDir.clear();
    mActivePackSharedTempDir.clear();
    if (mountDir.empty()) return true;
    restoreWorldPackDir(mountDir);
    if (!sharedTempDir.empty()) {
        try {
            core::io::packs::releaseReplayPackMount(mountDir, sharedTempDir);
        } catch (std::exception const& ex) {
            ports::logWarn("AndroidGameRuntime: failed to release replay resource packs: {}", ex.what());
        }
    } else {
        std::error_code ec;
        std::filesystem::remove_all(mountDir, ec);
    }
    return true;
}

} // namespace playback::platform::android
