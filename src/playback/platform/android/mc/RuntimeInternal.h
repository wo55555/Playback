#pragma once

#include "playback/io/ReplayPackArchive.h"
#include "playback/core/replay/ReplayScreenEffectPolicy.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/platform/android/runtime/EntityComponentProbe.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::platform::android::detail {

inline std::atomic<int32_t> mLevelDefaultGameType{-1};
inline std::atomic<int32_t> mReplayDefaultGameType{0};
inline std::atomic<int32_t> mCiSceneStackOffCache{-1};
inline std::atomic<int32_t> mMgMainSceneStackOff{-1};
inline thread_local bool mInFirstPersonHandPass{};

inline int32_t levelDefaultGameType() noexcept { return mLevelDefaultGameType.load(std::memory_order_acquire); }
inline void setLevelDefaultGameType(int32_t gameType) noexcept {
    mLevelDefaultGameType.store(gameType, std::memory_order_release);
}
inline int32_t replayDefaultGameType() noexcept { return mReplayDefaultGameType.load(std::memory_order_acquire); }
inline void setReplayDefaultGameType(int32_t gameType) noexcept {
    mReplayDefaultGameType.store(gameType, std::memory_order_release);
}
inline int32_t cachedCiSceneStackOff() noexcept { return mCiSceneStackOffCache.load(std::memory_order_acquire); }
inline int32_t mgMainSceneStackOff() noexcept { return mMgMainSceneStackOff.load(std::memory_order_acquire); }
inline void setCachedSceneStackOffsets(int32_t ciOff, int32_t mgMainOff) noexcept {
    mCiSceneStackOffCache.store(ciOff, std::memory_order_release);
    mMgMainSceneStackOff.store(mgMainOff, std::memory_order_release);
}

struct alignas(16) OverlayFollowState {
    bool  following{};
    bool  thirdPersonFollow{};
    float viewWeight{};
    float sleepTicks{};
};
int64_t committedOverlayTick();

// The runtime is a singleton. Trampolines use the same dispatch leases and
// shutdown drain as HookOwner; only scalar presentation state crosses threads.
struct PresentationHooks {
    void *             setupOriginal{}, *handsOriginal{}, *renderLevelOriginal{}, *alphaOriginal{};
    void*              mOrigItemInHandRendererTick{};
    std::atomic_bool   itemInHandRendererTickHooked{};
    std::atomic_bool   setup{}, hands{}, particle{}, frame{}, renderLevel{}, alpha{};
    void*              particleRenderOriginal[3]{};
    std::atomic_bool   particleRenderInstalled[3]{}, particleRenderHooked{};
    std::atomic_bool   active{}, closing{};
    std::atomic<OverlayFollowState> overlayFollow{};
    std::atomic_bool   restorePending{}, previewEnabled{};
    std::atomic_bool   mHideFirstPersonHands{}, pauseParticles{};
    std::atomic<float> roll{}, partialTick{-1.f};
    std::atomic<int>   drivenHudGameType{-1};

    bool frameReady() const noexcept { return frame && (renderLevel || alpha); }
    void reset() noexcept {
        overlayFollow.store({}, std::memory_order_release);
        mHideFirstPersonHands = pauseParticles = false;
        roll                                   = 0.f;
        partialTick                            = -1.f;
        drivenHudGameType.store(-1, std::memory_order_release);
    }
};
inline PresentationHooks presentationHooks;
void                     setupCameraDetour(void*, void*, float);
bool                     shouldRenderHandsDetour(void*);
void                     itemInHandRendererTickDetour(void*);
void                     renderLevelAlphaDetour(void*, void*, void const*);
float                    frameAlphaDetour(void*);
bool                     observerBindingsReady(AndroidGameAnchors const&) noexcept;
void*                    liveWeather(void* level, int32_t dimension, AndroidGameAnchors const&) noexcept;
void resetWorldEnvFrameCaches() noexcept;
bool hasSavedWeatherFog(game::WorldGuard guard) noexcept;
void applyWeatherFog(game::WorldGuard guard, void* weather, AndroidGameAnchors const& a,
                     bool disable, visuals::ReplayWeatherMode mode) noexcept;
void*                    cachedActorRenderDispatcher(uint64_t session) noexcept;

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
using OptionsGetEcoModeFn      = bool (*)(void* options);
using OptionsSetEcoModeFn      = void (*)(void* options, bool enabled);
using OreUiRouterPushRouteFn   = bool (*)(void* router, void const* routeStr, uint8_t mode);
using OpenPauseMenuInvokeFn    = void (*)(void* unused, void* clientInstance);
using AppPlatformGetFocusStateFn = int32_t (*)(void* appPlatform);
using LrcCameraPosUpdaterFn    = void (*)(void* lrc, void* camState);
using LrpGetFovFn              = float (*)(void* lrp, float alpha, bool applyEffects);
using LrpGetFovWithoutGameplayFn = float (*)(void* self);
using DimensionGetTimeOfDayFn  = float (*)(void* dim, int32_t time, float alpha);
using LrpTickRainFn            = void (*)(void* lrp);
using TheEndDimensionTickFn    = void (*)(void* dim);
using ContainerIsStillValidFn  = bool (*)(void* ctrl);
using ScreenViewRenderFn       = void (*)(void* screen, void* uiRenderContext);
using ParticleEngineTickFn     = void (*)(void* engine, float deltaSeconds, bool paused);
using LrcRenderSkyFn           = void (*)(void*, void*, void*, void*);
using LrcRenderCloudsFn        = void (*)(void*);
// Forward x0..x6; shorter AArch64 layouts ignore trailing registers.
using SceneClearPassCreateFn = void* (*)(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6);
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
using SsfPlayAtFn = uint64_t (*)(
    void*, void const*, void const*, void const*, uint64_t, float, float, float, float, float, bool, float, float,
    bool, bool, SsfServerSoundHandleOpt, int32_t, float
);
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

inline constexpr size_t   kMaxQueuedGameTasks       = 2048;
inline constexpr size_t   kMaxCleanupGameTasks      = kMaxQueuedGameTasks + 8;
inline constexpr size_t   kMaxSerializedPacketBytes = 32u * 1024u * 1024u;
inline constexpr uint32_t kActorUniqueIdComponentId = 0x18F957AFu;
inline constexpr uint32_t kActorTypeComponentId     = 0x4F6BA419u;
inline constexpr uint32_t kActorGameTypeComponentId = 0x88D3EDDFu;
inline constexpr int32_t  kGameTypeSpectator        = 6;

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

struct ChunkPosData {
    int32_t x{0};
    int32_t z{0};
};
static_assert(sizeof(ChunkPosData) == 8);

struct BlockPosData {
    int32_t x{0};
    int32_t y{0};
    int32_t z{0};
};
static_assert(sizeof(BlockPosData) == 12);

// Non-trivial destructors select AAPCS64 x8 sret. Callers release the game-owned storage separately.
struct RawUniquePtr {
    void* ptr{nullptr};
    RawUniquePtr() noexcept = default;
    ~RawUniquePtr() noexcept {}
};
static_assert(sizeof(RawUniquePtr) == 8 && !std::is_trivially_destructible_v<RawUniquePtr>);

struct RawActorVector {
    void** begin{nullptr};
    void** end{nullptr};
    void** cap{nullptr};
    RawActorVector() noexcept = default;
    ~RawActorVector() noexcept {}
};
static_assert(sizeof(RawActorVector) == 24 && !std::is_trivially_destructible_v<RawActorVector>);

struct McVarIntDataOutput {
    void const* vptr{nullptr};
    void*       stream{nullptr};
};
static_assert(sizeof(McVarIntDataOutput) == 16);

// Type at +40, height maps at +41..296 and +299..554, flags at +297 and +555.
struct alignas(16) SubChunkHeightMapBuffer {
    uint8_t bytes[576]{};
};
static_assert(sizeof(SubChunkHeightMapBuffer) == 576);

using GetExistingChunkFn = AndroidGameRuntime::RawSharedPtr (*)(void* chunkSource, ChunkPosData const* pos);
using OnSubChunkLoadedFn =
    void (*)(void* clientLevel, void* chunkSource, void* levelChunk, int16_t absoluteY, bool isInitialLoad);
using LevelChunkRecomputeHeightMapFn = void (*)(void* levelChunk, bool isClient);
using GetRenderChunkCoordinatorFn    = AndroidGameRuntime::RawSharedPtr (*)(void* levelRenderer, int32_t dimId);
using RenderChunkSetDirtyFn = void (*)(
    void* coordinator, BlockPosData const* minPos, BlockPosData const* maxPos, bool flag3, bool flag4, bool flag5
);
using SubChunkSerializeFn                = void (*)(void const* subChunk, void* dataOutput, bool network);
using SubChunkBoolFn                     = bool (*)(void const* subChunk);
using LevelChunkSerializeBiomesFn        = void (*)(void const* levelChunk, void* dataOutput);
using LevelChunkSerializeBorderBlocksFn  = bool (*)(void const* levelChunk, void* dataOutput);
using LevelChunkSerializeBlockEntitiesFn = void (*)(void const* levelChunk, void* dataOutput, void const* saveCtx);
using LevelChunkSerializeSubChunkBlockEntitiesFn =
    void (*)(void const* levelChunk, void* dataOutput, BlockPosData const* subChunkPos, void const* saveCtx);
using LevelChunkPopulateHeightMapFn  = void (*)(void* levelChunk, int16_t subChunkIndex, void* outBuf);
using LevelGetRuntimeActorListFn     = RawActorVector (*)(void* level);
using ActorTryCreateAddActorPacketFn = RawUniquePtr (*)(void* actor);
using ActorBoolFn                    = bool (*)(void const* actor);
using MovementInterpolatorStopFn     = void (*)(void* interpolator);
using ActorSetPosFn                  = void (*)(void* actor, Vec3Data const* pos);
using ActorSetRotFn                  = void (*)(void* actor, Vec2Data const* rot);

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
inline constexpr CheckBlockFn kCheckBlockVtable[7] =
    {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, [](void const*, void const*, void const*, bool const*) {
         return true;
     }};
inline constexpr CheckBlockFn const* kCheckBlockVptr = kCheckBlockVtable;
struct alignas(16) McLibcxxFunction {
    uint8_t                    buffer[32]{};
    CheckBlockFn const* const* function = &kCheckBlockVptr;
};
static_assert(offsetof(McLibcxxFunction, function) == 0x20);

// AAPCS64 returns this aggregate indirectly through x8, leaving x0 for BlockSource*.
struct McHitResult {
    alignas(8) uint8_t hit[0x88];
};
static_assert(sizeof(McHitResult) == 0x88 && sizeof(game::Vec3) == 12);
using ClipFn = McHitResult (*)(
    void*,
    game::Vec3 const&,
    game::Vec3 const&,
    bool,
    int,
    int,
    bool,
    bool,
    void*,
    McLibcxxFunction const&,
    bool
);

float rayDistance(game::Vec3 a, game::Vec3 b) noexcept;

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

template <class T = void>
struct ScopedAtomicPtr {
    std::atomic<T*>& target;
    T*               previous;

    ScopedAtomicPtr(std::atomic<T*>& t, T* v) noexcept
        : target(t), previous(t.exchange(v, std::memory_order_acq_rel)) {}
    ~ScopedAtomicPtr() noexcept { target.store(previous, std::memory_order_release); }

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

inline thread_local int gHudEvalDepth{0};

[[nodiscard]] inline bool inHudEval() noexcept { return gHudEvalDepth > 0; }

struct ScopedHudEvalGuard {
    ScopedHudEvalGuard() noexcept { ++gHudEvalDepth; }
    ~ScopedHudEvalGuard() noexcept { --gHudEvalDepth; }

    ScopedHudEvalGuard(ScopedHudEvalGuard const&)            = delete;
    ScopedHudEvalGuard& operator=(ScopedHudEvalGuard const&) = delete;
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

inline bool hasInlineSubChunkLayout(AndroidGameAnchors const& a) noexcept {
    return a.levelChunkSubChunksOff >= 0 && a.subChunkStride > 0 && a.dimensionHeightRangeOff >= 0;
}

inline bool subChunkAccessReady(AndroidGameAnchors const& a) noexcept {
    return a.hasLevelChunkGetSubChunkAnchor()
        && (a.levelChunkGetSubChunkVa ? isCodePtrInImage(a.levelChunkGetSubChunkVa, a) : hasInlineSubChunkLayout(a))
        && a.hasSubChunkPlaceHolderAnchor()
        && (isCodePtrInImage(a.subChunkIsPlaceHolderVa, a)
            || (a.subChunkBlocksOff >= 0 && isCodePtrInImage(a.placeholderBlockLookupVa, a)
                && isSaneAddr(a.placeholderBlockRegVa) && isSaneAddr(a.placeholderBlockNameVa)));
}

inline bool subChunkSerializationReady(AndroidGameAnchors const& a) noexcept {
    // All supported builds expose the direct serializer. Never call a layer callback as SubChunk::serialize.
    return a.hasSubChunkSerializeAnchor() && isCodePtrInImage(a.subChunkSerializeVa, a)
        && a.hasPopulateHeightMapAnchor()
        && (isCodePtrInImage(a.levelChunkPopulateHeightMapVa, a)
            || (a.levelChunkHeightMapOff >= 0 && hasInlineSubChunkLayout(a)));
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

[[nodiscard]] bool isValidVtable(uintptr_t va, AndroidGameAnchors const& a) noexcept;

[[nodiscard]] bool hasPersistentNbtHooks(AndroidGameAnchors const& a) noexcept;

using McDestructor = void (*)(void*);
using McTagOwner   = std::unique_ptr<void, McDestructor>;

[[nodiscard]] McTagOwner readPersistentTag(AndroidGameAnchors const& a, std::string_view bytes);

// Copies [address, address + bytes) without ever raising. process_vm_readv returns EFAULT for an
// unmapped page instead of delivering SIGSEGV to the native crash handler. A short or failed read is a miss.
[[nodiscard]] bool readProcessMemory(uintptr_t address, size_t bytes, void* out) noexcept;

template <typename T>
[[nodiscard]] inline T readField(void const* base, int32_t offset) noexcept {
    T val{};
    std::memcpy(&val, static_cast<uint8_t const*>(base) + offset, sizeof(T));
    return val;
}

struct InlineSubChunk {
    uint8_t* ptr{};
    int32_t  index{};
};

inline InlineSubChunk inlineSubChunk(void* level, int16_t absY, AndroidGameAnchors const& a) noexcept {
    if (!hasInlineSubChunkLayout(a)) return {};
    auto* dim = readField<void*>(level, 0x30);
    if (!isSanePtr(dim)) return {};
    auto const minY   = readField<int16_t>(dim, a.dimensionHeightRangeOff);
    auto const relIdx = static_cast<int32_t>(absY) - (static_cast<int32_t>(minY) >> 4);
    auto*      begin  = readField<uint8_t*>(level, a.levelChunkSubChunksOff);
    auto*      end    = readField<uint8_t*>(level, a.levelChunkSubChunksOff + 8);
    if (!isSanePtr(begin) || !isSanePtr(end) || end < begin) return {};
    auto const stride = static_cast<size_t>(a.subChunkStride);
    auto const count  = static_cast<size_t>(end - begin) / stride;
    if (relIdx < 0 || static_cast<size_t>(relIdx) >= count) return {};
    return {begin + static_cast<size_t>(relIdx) * stride, relIdx};
}

template <typename T>
inline void writeField(void* base, int32_t offset, T const& val) noexcept {
    std::memcpy(static_cast<uint8_t*>(base) + offset, &val, sizeof(T));
}

[[nodiscard]] uintptr_t
resolveInstanceVtableFn(void const* obj, int slot, uintptr_t fallbackVa, AndroidGameAnchors const& a) noexcept;

[[nodiscard]] void* resolveMinecraftNewFn() noexcept;

[[nodiscard]] void* resolveMinecraftDeleteFn() noexcept;

[[nodiscard]] uintptr_t resolveCiGetSceneStackVa(AndroidGameAnchors const& anchors) noexcept;

[[nodiscard]] int32_t resolveCiSceneStackOff(AndroidGameAnchors const& anchors) noexcept;

[[nodiscard]] int32_t resolveMgMainSceneStackOff(AndroidGameAnchors const& anchors) noexcept;

[[nodiscard]] int32_t readScheduledPopCount(AndroidGameRuntime const& rt, void* ci);

[[nodiscard]] std::string_view viewMcLibcxxString(void const* ptr) noexcept;

[[nodiscard]] std::string decodeAndFreeMcString(McLibcxxString& raw, void* deleteFnPtr);

[[nodiscard]] std::string
extractAndFreeMcPacketBuffer(McLibcxxString& raw, void* deleteFnPtr, bool* outOversized = nullptr);

// Mirrors libc++ std::__shared_weak_count::__release_shared() directly so both object
// destruction (vtable[2]) and control-block deallocation (vtable[3]) run in libminecraftpe.so.
void releaseMcSharedPtr(AndroidGameRuntime::RawSharedPtr& sp) noexcept;

struct ScopedMcSharedPtr {
    AndroidGameRuntime::RawSharedPtr sp{};

    explicit ScopedMcSharedPtr(AndroidGameRuntime::RawSharedPtr raw) noexcept : sp(raw) {}
    ~ScopedMcSharedPtr() noexcept { releaseMcSharedPtr(sp); }

    ScopedMcSharedPtr(ScopedMcSharedPtr const&)            = delete;
    ScopedMcSharedPtr& operator=(ScopedMcSharedPtr const&) = delete;
};

[[nodiscard]] int getPacketId(void const* pkt, AndroidGameAnchors const& a) noexcept;

[[nodiscard]] std::optional<uint32_t> getPacketSerializationMode(void const* pkt, AndroidGameAnchors const& a) noexcept;

[[nodiscard]] std::string
serializePacket(void const* pkt, AndroidGameAnchors const& a, void* deleteFnPtr, bool* outOversized = nullptr);

void warnOversizedPacket(uint16_t packetId);

[[nodiscard]] void* getMinecraftGamePtr(void* ci, AndroidGameAnchors const& a) noexcept;

[[nodiscard]] void* getLevelRendererPtr(void* ci, AndroidGameAnchors const& a) noexcept;

extern thread_local bool gDrivingFmodNrtUpdate;

struct FmodDriveScopeGuard {
    bool prev{false};
    FmodDriveScopeGuard() noexcept : prev(gDrivingFmodNrtUpdate) { gDrivingFmodNrtUpdate = true; }
    ~FmodDriveScopeGuard() noexcept { gDrivingFmodNrtUpdate = prev; }

    FmodDriveScopeGuard(FmodDriveScopeGuard const&)            = delete;
    FmodDriveScopeGuard& operator=(FmodDriveScopeGuard const&) = delete;
};

[[nodiscard]] void* getLevelListCachePtr(void* mg, AndroidGameAnchors const& a) noexcept;

[[nodiscard]] bool hasLocalServerInstance(void* mg, AndroidGameAnchors const& a) noexcept;

[[nodiscard]] bool reportsInServer(void* mg, AndroidGameAnchors const& a) noexcept;

[[nodiscard]] bool isRemoteServerActive(void* mg, AndroidGameAnchors const& a) noexcept;

[[nodiscard]] bool isAnyServerActive(void* mg, AndroidGameAnchors const& a) noexcept;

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
) noexcept;

[[nodiscard]] uintptr_t
resolveRprVtableFn(void* rpr, int slot, uintptr_t expectedVa, AndroidGameAnchors const& a) noexcept;

// ARM64 PackIdVersion: mce::UUID, SemVersion with two non-owning StaticOptimizedStrings, PackType.
// Only represent exact numeric versions; never substitute an any-version lookup.
alignas(8) inline constexpr char kEmptyPackLabel[] = "";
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

[[nodiscard]] bool parseReplayPackKey(std::string_view key, ReplayPackIdentity& id);

[[nodiscard]] bool
collectReplayPackIdentities(core::io::packs::PreparedPackMount const& mount, std::vector<ReplayPackIdentity>& expected);

[[nodiscard]] bool canVerifyReplayPacks(AndroidGameAnchors const& a) noexcept;

[[nodiscard]] bool repositoryMatchesReplayPacks(
    void*                                  repository,
    AndroidGameAnchors const&              a,
    std::vector<ReplayPackIdentity> const& expected,
    bool                                   shouldBeLoaded
);

[[nodiscard]] bool
prepareWorldPackDir(std::filesystem::path const& mountDir, std::filesystem::path const& embeddedDir) noexcept;

void restoreWorldPackDir(std::filesystem::path const& mountDir) noexcept;

bool clientInstanceUpdateDetour(void* ci, bool a, bool b);

void levelTickDetour(void* level);

void serverLevelSubTickDetour(void* serverLevel);

void loopbackSendDetour(void* sender, void* packet);

uint32_t minecraftScreenControllerTickDetour(void* controller);

uint32_t startMenuScreenControllerTickDetour(void* controller);

AndroidGameRuntime::RawSharedPtr createPacketDetour(int packetId);

constexpr uint32_t fnv1a32(std::string_view s) noexcept {
    uint32_t hash = 0x811c9dc5u;
    for (char const ch : s) {
        hash ^= static_cast<uint8_t>(ch);
        hash *= 0x01000193u;
    }
    return hash;
}

bool optionsGetHideHudDetour(void* self);
bool hudTouchControlsVisibleDetour(void* self);

uint32_t screenControllerHandleEventDetour(void* ctrl, void* screenEvent);

bool screenControllerBind4Detour(
    void*       ctrl,
    void const* bindingName,
    uint32_t    bindingHash,
    void const* bindingNameOverride,
    void*       bag
);

uint32_t hudScreenControllerTickDetour(void* ctrl);

void lrcCameraPosUpdaterDetour(void* lrc, void* camState);


float dimensionGetTimeOfDayDetour(void* dim, int32_t time, float alpha);

void lrpTickRainDetour(void* lrp);

void theEndDimensionTickDetour(void* dim);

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
);

void screenViewRenderDetour(void* screen, void* uiRenderContext);

void particleEngineTickDetour(void* engine, float deltaSeconds, bool paused);

void* sceneClearPassCreateDetour(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6);

void lrcRenderSkyDetour(void* arg0, void* arg1, void* arg2, void* arg3);

void lrcRenderCloudsDetour(void* closure);

void mcUpdateGraphicsDetour(void* mg, void const* ci, void const* timer);

void gameRendererRenderCurrentFrameDetour(void* gr, float partialTick);

void clientInstanceOnTickDetour(void* ci, int nTick, int maxTick);

void timerAdvanceTimeDetour(void* timer, float maxDelta, bool isSim);

uintptr_t renderChunkEndRebuildDetour(
    void*     renderChunkShared,
    uintptr_t a1,
    uintptr_t a2,
    uintptr_t a3,
    uintptr_t a4,
    uintptr_t a5,
    uintptr_t a6,
    uintptr_t a7
);

void ssfUpdateDetour(void* ssf, float dt);

bool ssfLoadFromMemoryDetour(void* ssf, void const* corePath, char const* data, uint64_t size);
uint64_t ssfPlayAtDetour(
    void* ssf, void const* soundPath, void const* soundEvent, void const* eventName, uint64_t soundHandle,
    float x, float y, float z, float volume, float pitch, bool is3D, float minDistance, float maxDistance,
    bool useLegacyMaxDistance, bool isTTS, SsfServerSoundHandleOpt serverSoundHandle, int32_t loopCount,
    float volumeBase
);
static_assert(std::is_same_v<SsfPlayAtFn, decltype(&ssfPlayAtDetour)>);

int ssfUpdateThunkDetour(void* ssf);

uintptr_t ssfStreamPauseDetour(void* ssf, uintptr_t a1, uintptr_t a2, uintptr_t a3);

void actorRenderDispatcherRender6Detour(
    void*       self,
    void*       ctx,
    void*       actor,
    void const* cameraTargetPos,
    void const* pos,
    void const* rot,
    bool        ignoreLighting
);

void actorRenderDispatcherRender5Detour(
    void*       self,
    void*       ctx,
    void*       actor,
    void const* pos,
    void const* rot,
    bool        ignoreLighting
);

void actorRenderDispatcherRender3Detour(void* self, void* ctx, void* actor, bool ignoreLighting);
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
extern RuntimeDispatch&      gDispatch;
extern thread_local unsigned gLeaseDepth;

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

extern std::array<HookEntry, AndroidGameRuntime::kMaxContainerKeepOpenHooks> const kContainerIsStillValidTrampolines;
#endif

void proxyDispatcherDtor(void*) noexcept;

void proxyDispatcherHandle(
    void const*                       dispatcher,
    void const*                       netId,
    void*                             callback,
    AndroidGameRuntime::RawSharedPtr* pktSp
);

alignas(8) extern void const* const kProxyDispatcherVtable[4];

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
        if (!removed)
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: optional hook retained for retry");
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
);
#endif

} // namespace playback::platform::android::detail

namespace playback::platform::android {

// Env.cpp keeps the biome hook probe local to its translation unit.
namespace {
[[maybe_unused]] bool isBiomeTemperatureHooked() noexcept;
}

struct AndroidGameRuntime::PackOwnership {
    std::vector<detail::ReplayPackIdentity> identities;
};

class AndroidGameRuntime::ScopedCapturedItemRegistry {
public:
    explicit ScopedCapturedItemRegistry(AndroidGameRuntime const& runtime) noexcept;
    ScopedCapturedItemRegistry(ScopedCapturedItemRegistry const&)            = delete;
    ScopedCapturedItemRegistry& operator=(ScopedCapturedItemRegistry const&) = delete;
    ~ScopedCapturedItemRegistry() noexcept;

private:
    alignas(8) uint8_t mScopeBuf[0x18]{};
    void (*mDtor)(void*){nullptr};
};

struct AndroidGameRuntime::HookOwner {
    struct PortalData {
        float time, rotation, option;
        uint32_t hasValue;
    };
    static_assert(sizeof(PortalData) == 16);
    static void togglePerspectiveDetour(void* client);
    static PortalData vanillaCameraApiTryGetPortalDataDetour(void* self);
    static void hudVignetteRendererRenderDetour(void* self, void* uiRenderContext, void* client, void* owner, int pass);
    static std::optional<core::replay::ScreenEffectSample>
    sampleSubjectScreenEffect(void* subject, AndroidGameAnchors const& a);
    struct OverlayVec3 {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
    };
    static void*       resolveActiveFollowedSubjectActor();
    static bool        isPlayerActorPointer(void* actor);
    static bool        isLocalPlayerActor(void* actor);
    static bool        playerIsScopingDetour(void* player);
    static bool        actorHasEffectDetour(void* actor, int effectId);
    static void const* actorGetEffectDetour(void* actor, int effectId);
    static OverlayVec3 vanillaOffsetGetCameraPosDetour(void* actor, float alpha);
    static bool        actorIsOnFireDetour(void* actor);
    static bool        onHscShowSurvivalUi(void* controller);
    static bool        onActorIsSpectator(void* actor);
    static void        itemInHandRendererOverlayDetour(
        void* self, void* screenCtx, void* arg2, void* actor, void* arg4, float alpha
    );

    void*             origPlayerIsScoping{};
    void*             origActorHasEffect{};
    void*             origActorGetEffect{};
    void*             origVanillaOffsetGetCameraPos{};
    void*             origActorIsOnFire{};
    void*             origItemInHandRendererOverlay{};
    void*             origTogglePerspective{};
    void*             origVanillaCameraApiTryGetPortalData{};
    void*             origHudVignetteRendererRender{};
    void*             mOrigHscShowSurvivalUi{};
    void*             mOrigActorIsSpectator{};
    std::atomic<bool> togglePerspectiveHooked{false};
    std::atomic<bool> vanillaCameraApiTryGetPortalDataHooked{false};
    std::atomic<bool> hudVignetteRendererRenderHooked{false};
    std::atomic<bool> playerIsScopingHooked{false};
    std::atomic<bool> actorHasEffectHooked{false};
    std::atomic<bool> actorGetEffectHooked{false};
    std::atomic<bool> vanillaOffsetGetCameraPosHooked{false};
    std::atomic<bool> actorIsOnFireHooked{false};
    std::atomic<bool> itemInHandRendererOverlayHooked{false};
    std::atomic<bool> mHscShowSurvivalUiHooked{false};
    std::atomic<bool> mActorIsSpectatorHooked{false};

    static float selectFov(AndroidGameRuntime& runtime, float nativeFov);
    static float lrpGetFovDetour(void* lrp, float alpha, bool applyEffects);
    static float lrpGetFovWithoutGameplayDetour(void* self);
    static_assert(std::is_same_v<decltype(&lrpGetFovWithoutGameplayDetour), detail::LrpGetFovWithoutGameplayFn>);

    void*             origLrpGetFovWithoutGameplay{};
    std::atomic<bool> lrpGetFovWithoutGameplayHooked{false};

    static bool    oreUiRouterPushRouteDetour(void* router, void const* routeStr, uint8_t mode);
    static void    openPauseMenuDetour(void* unused, void* clientInstance);
    static int32_t appPlatformGetFocusStateDetour(void* appPlatform);
    static_assert(std::is_same_v<decltype(&oreUiRouterPushRouteDetour), detail::OreUiRouterPushRouteFn>);
    static_assert(std::is_same_v<decltype(&openPauseMenuDetour), detail::OpenPauseMenuInvokeFn>);
    static_assert(std::is_same_v<decltype(&appPlatformGetFocusStateDetour), detail::AppPlatformGetFocusStateFn>);

    void*             origOreUiRouterPushRoute{};
    void*             origOpenPauseMenu{};
    void*             origAppPlatformGetFocusState{};
    std::atomic<bool> oreUiRouterPushRouteHooked{false};
    std::atomic<bool> openPauseMenuHooked{false};
    std::atomic<bool> appPlatformGetFocusStateHooked{false};
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    detail::HookHandle updateHook, levelTickHook, packetHook, mscTickHook, smscTickHook, serverSubTickHook;
    detail::HookHandle createPacketHook, optionsGetHideHudHook, scHandleEventHook, scBind4Hook, hscTickHook;
    detail::HookHandle hscShowSurvivalUiHook, actorIsSpectatorHook;
    detail::HookHandle hudTouchControlsVisibleHook;
    struct VtableSlotPatch {
        uintptr_t* slotAddr{};
        uintptr_t  origVa{};
        bool       patched{};
    };
    detail::HookHandle             oreUiRouterPushRouteHook, openPauseMenuHook;
    std::array<VtableSlotPatch, 2> appPlatformGetFocusStatePatches{};
    detail::HookHandle lrcCameraPosUpdaterHook, lrpGetFovHook, dimensionGetTimeOfDayHook, lrpTickRainHook;
    detail::HookHandle lrpGetFovWithoutGameplayHook;
    detail::HookHandle setupCameraHook, handsHook, renderLevelAlphaHook, frameAlphaHook;
    detail::HookHandle itemInHandRendererTickHook;
    detail::HookHandle togglePerspectiveHook, vanillaCameraApiTryGetPortalDataHook, hudVignetteRendererRenderHook;
    detail::HookHandle playerIsScopingHook, actorHasEffectHook, actorGetEffectHook, vanillaOffsetGetCameraPosHook,
        actorIsOnFireHook, itemInHandRendererOverlayHook;
    detail::HookHandle particleRenderHooks[3];
    detail::HookHandle theEndDimensionTickHook, extractRenderTextObjectsHook, screenViewRenderHook,
        particleEngineTickHook;
    detail::HookHandle sceneClearPassCreateHook, lrcRenderSkyHook, lrcRenderCloudsHook;
    detail::HookHandle bgfxGlSubmitHook, bgfxGlContextResizeHook, mcUpdateGraphicsHook, timerAdvanceTimeHook;
    detail::HookHandle clientInstanceOnTickHook, gameRendererRenderCurrentFrameHook, renderChunkEndRebuildHook;
    detail::HookHandle ssfUpdateHook, ssfLoadFromMemoryHook, ssfPlayAtHook, ssfUpdateThunkHook, ssfStreamPauseHook;
    detail::HookHandle actorRenderDispatcherRender6Hook, actorRenderDispatcherRender5Hook,
        actorRenderDispatcherRender3Hook;
    std::array<detail::HookHandle, AndroidGameRuntime::kMaxContainerKeepOpenHooks> containerIsStillValidHooks;
#endif

    [[nodiscard]] bool tryUnhook();
};

// Permanent storage for per-dispatcher proxy wrappers.
// Elements live in a deque and are never removed on shutdown so any already-created
// in-flight Packet can still safely restore and forward to its original handler.
struct AndroidGameRuntime::ProxyRegistry {
    std::shared_mutex                                         mutex;
    std::deque<detail::ProxyDispatcher>                       storage;
    std::unordered_map<void const*, detail::ProxyDispatcher*> byOriginal;
    std::deque<detail::ProxyPacketVtable>                     packetTables;
    std::unordered_map<uintptr_t, detail::ProxyPacketVtable*> packetByOriginal;
    std::unordered_set<uintptr_t>                             packetVtables;

    static detail::ProxyPacketVtable const* fromSlots(uintptr_t vt) noexcept;
    static detail::RawResult                proxyPacketReadWithCtx(void* pkt, void* robs, void const* ctx);
};

} // namespace playback::platform::android

namespace playback::platform::android::mc {

struct ActorPosture {
    bool sneaking{};
    bool swimming{};
    bool crawling{};
    bool gliding{};
    bool sleeping{};
    bool actorSleeping{};
};

struct ActorOffhandGetter {
    uintptr_t setOffhandVa{};
    uintptr_t getHandContainerVa{};
    int32_t   ctxOff{-1};
    int32_t   getItemOff{-1};
    bool      valid{};
};

[[nodiscard]] bool               isActorRiding(void* actor, AndroidGameAnchors const& a);
[[nodiscard]] bool               isActorSleeping(void* actor, AndroidGameAnchors const& a);
void                             syncPlayerSleepingState(AndroidGameRuntime& rt, void* actor, bool sleeping);
void                             clearPlayerSleepingStateCache() noexcept;
[[nodiscard]] ActorPosture       readActorPosture(void* actor, AndroidGameAnchors const& a, bool player);
[[nodiscard]] void const*        readActorArmorSlotItem(void* actor, int slot, AndroidGameAnchors const& a);
[[nodiscard]] ActorOffhandGetter resolveActorOffhandGetter(uintptr_t setOffhandVa, AndroidGameAnchors const& a);
[[nodiscard]] void const*        readActorOffhandSlotItem(void* actor, AndroidGameAnchors const& a);
void applyWalkAnimation(
    void*                     actor,
    AndroidGameAnchors const& a,
    float                     speedO,
    float                     speed,
    float                     pos,
    std::optional<float>      walkDistDelta
);
void decayWalkDistPrev(void* actor, AndroidGameAnchors const& a);

} // namespace playback::platform::android::mc

namespace playback::game::world::internal {

void publishOverlayFollowForRender(platform::android::AndroidGameRuntime& rt, void* ci);

} // namespace playback::game::world::internal
