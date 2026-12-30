#pragma once

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/camera/CameraProjectionQueue.h"
#include "playback/core/recording/ClientTickDeduplicator.h"
#include "playback/core/replay/EntityRenderPoseStore.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/ObserverStateLease.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/model/ReplayWorldSpec.h"
#include "playback/core/replay/SeekFreezeController.h"
#include "playback/core/replay/OfflineTickGate.h"
#include "playback/core/ui/RecordingHudModel.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/exporting/OfflineRenderTimeState.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/WorldTypes.h"
#include "playback/platform/android/runtime/AndroidGameAnchors.h"
#include "playback/platform/android/runtime/AndroidWeatherPin.h"
#include "playback/platform/android/runtime/LocalDimensionReadLatch.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::game {
struct Context;
}

namespace playback::platform::android {

namespace detail {
struct ScopedMcSharedPtr;
}

// Player state vectors use eye height; teleport requests and observer samples use feet.
[[nodiscard]] constexpr float playerFeetToEyeY(float feetY) noexcept { return feetY + core::camera::kPlayerEyeHeight; }
[[nodiscard]] constexpr float playerEyeToFeetY(float eyeY) noexcept { return eyeY - core::camera::kPlayerEyeHeight; }

using AndroidLivePose = game::PlayerPose;

// Passed by value on the AAPCS64 stack immediately before loopCount.
struct SsfServerSoundHandleOpt {
    uint64_t lo = 0;
    uint64_t hi = 0;
};
static_assert(sizeof(SsfServerSoundHandleOpt) == 16 && alignof(SsfServerSoundHandleOpt) == 8);

struct ActiveWorldIdentity {
    uint64_t    worldSessionId{};
    std::string levelId, worldName;
    bool        inServer{};
};

struct LocalIdentitySnapshot {
    uint64_t                       worldSessionId{};
    bool                           playerAvailable{};
    std::optional<int64_t>         uniqueId;
    std::optional<uint64_t>        runtimeId;
    std::optional<game::UuidBytes> uuid;
    int32_t                        gameType{};
    [[nodiscard]] bool             isValid() const noexcept {
        return worldSessionId && playerAvailable && uniqueId && *uniqueId && *uniqueId != -1 && runtimeId && *runtimeId
            && *runtimeId != UINT64_MAX;
    }
};

struct DimensionTransitionSnapshot {
    int32_t localDimensionId{-1};
    bool    playerAvailable{}, clientAvailable{}, waitingForAck{}, loadingScreenVisible{}, readyToRender{};
};

struct DimensionTeleportRequest {
    uint64_t                        generation{};
    int32_t                         targetDimensionId{-1};
    bool                            relocateWithinDimension{};
    std::optional<game::PlayerPose> targetPose;
    struct Cancellation {
        std::shared_ptr<std::atomic_bool> state;
        [[nodiscard]] bool                isCancelled() const noexcept { return state && state->load(); }
    } cancellation;
};
struct DimensionTeleportResult {
    enum class Status { Succeeded, Failed, Cancelled };
    uint64_t generation{};
    Status   status{Status::Failed};
};
using DimensionCompletion = std::function<void(DimensionTeleportResult)>;

struct PersistentBlockApplyResult {
    uint32_t                                              applied{}, wrongDimension{}, dropped{};
    std::vector<core::format::PersistentBlockUpdateEntry> deferred;
};

// View supplies level names as an additional check for queued native writes.
struct EnvironmentGuard {
    game::WorldGuard world{};
    std::string      expectedLevelId, expectedWorldName;
    EnvironmentGuard() = default;
    EnvironmentGuard(uint64_t generation, uint64_t session, std::string levelId, std::string worldName);
};

struct RuntimeCapabilityFlags {
    bool anchorsResolved{};
    bool updateHooked{};
    bool levelTickHooked{};
    bool packetHooked{};
    bool serverSubTickHooked{};
    bool createPacketHooked{};
    bool dimensionGetTimeOfDayHooked{};
    bool lrpTickRainHooked{};
    bool solidSkyHooked{};
    bool exportClockHooked{};
    bool fmodNrtHooked{};
    bool entityRenderHooked{};
    bool resourcePackRepoReady{};
    bool hasClient{};
    bool hasScreenModel{};
    bool worldLaunchReady{};
    bool inWorld{};
};
static_assert(std::is_trivially_copyable_v<RuntimeCapabilityFlags>);

struct AndroidRuntimeStatus {
    bool        anchorsResolved{false};
    bool        updateHooked{false};
    bool        levelTickHooked{false};
    bool        packetHooked{false};
    bool        mscTickHooked{false};
    bool        serverSubTickHooked{false};
    bool        createPacketHooked{false};
    bool        optionsGetHideHudHooked{false};
    bool        scHandleEventHooked{false};
    bool        scBindHooked{false};
    bool        hscTickHooked{false};
    bool        dimensionGetTimeOfDayHooked{false};
    bool        lrpTickRainHooked{false};
    bool        theEndDimensionTickHooked{false};
    bool        solidSkyHooked{false};
    bool        exportClockHooked{false};
    bool        bgfxExportResizeHooked{false};
    bool        renderChunkHooked{false};
    bool        fmodNrtHooked{false};
    bool        entityRenderHooked{false};
    bool        resourcePackRepoReady{false};
    bool        nativeUiHooked{false};
    bool        hasClient{false};
    bool        hasScreenModel{false};
    bool        worldLaunchReady{false};
    bool        inWorld{false};
    std::string majorLine;
    std::string buildIdHex;
    std::string topScreen;
    uint64_t    updateTicks{0};
    uint64_t    levelTicks{0};
    uint64_t    observedPackets{0};
    double      anchorResolveMs{0.0};
};

using NativeRecordUiState = core::ui::RecordUiState;
using NativeIndicatorPos  = core::ui::RecordingIndicatorPosition;
using NativeUiSnapshot    = core::ui::RecordingHudSnapshot;

struct NativeUiCallbacks {
    std::function<void()>             onOpenReplays;
    std::function<void()>             onRecordToggle;
    std::function<void()>             onRecordFinish;
    std::function<void()>             onRecordCancel;
    std::function<NativeUiSnapshot()> querySnapshot;
};

struct SoundSystemFmodTargets {
    uintptr_t updateFloat     = 0;
    uintptr_t updateThunk     = 0;
    uintptr_t enable          = 0;
    uintptr_t setOutputDevice = 0;
    uintptr_t streamPause     = 0;
    uintptr_t loadFromMemory  = 0;
    int32_t   fmodSystemOff   = -1;
    int32_t   enabledOff      = -1;
};

// Manages live Android ARM64 runtime hooks against libminecraftpe.so using resolved anchors.
class AndroidGameRuntime {
public:
    using TickCallback              = std::function<bool(int tickDelta, uint32_t packetsDelta)>;
    using PacketRecordCallback      = std::function<void(game::PacketView const&)>;
    using MemorySoundRecordCallback = std::function<void(game::MemorySoundEvent)>;
    using WorldExitCallback         = std::function<void()>;
    using EnvApplyCallback          = std::function<void(bool)>;
    using SeekFreezeInputProvider   = std::function<core::replay::SeekFreezeInputs()>;
    using WorldEntitiesProvider     = std::function<std::optional<std::vector<core::replay::WorldEntitySnapshot>>()>;

    // Matches libc++ std::shared_ptr<void> layout (16 bytes) with a non-trivial destructor
    // so AAPCS64 returns via x8 without mutating reference counts in packet creation detours.
    struct RawSharedPtr {
        void* ptr{nullptr};
        void* cntrl{nullptr};

        RawSharedPtr() noexcept                               = default;
        RawSharedPtr(RawSharedPtr const&) noexcept            = default;
        RawSharedPtr(RawSharedPtr&&) noexcept                 = default;
        RawSharedPtr& operator=(RawSharedPtr const&) noexcept = default;
        RawSharedPtr& operator=(RawSharedPtr&&) noexcept      = default;
        ~RawSharedPtr() noexcept {}
    };
    static_assert(sizeof(RawSharedPtr) == 16, "RawSharedPtr must be 16 bytes");
    static_assert(
        !std::is_trivially_destructible_v<RawSharedPtr>,
        "RawSharedPtr must be non-trivially destructible for AAPCS64 x8 sret"
    );

    // AAPCS64-exact bridge types for ActorRenderDispatcher::extractRenderTextObjects:
    // RawVec3 (HFA -> s0..s2), RawColor (HFA -> s4..s7), and RawOpaqueVector (non-trivial dtor -> x8 sret).
    struct RawVec3 {
        float x;
        float y;
        float z;
    };
    static_assert(sizeof(RawVec3) == 12, "RawVec3 must be 12 bytes");

    struct RawColor {
        float r;
        float g;
        float b;
        float a;
    };
    static_assert(sizeof(RawColor) == 16, "RawColor must be 16 bytes");

    struct RawOpaqueVector {
        void* begin = nullptr;
        void* end   = nullptr;
        void* cap   = nullptr;

        RawOpaqueVector() noexcept              = default;
        RawOpaqueVector(RawOpaqueVector const&) = delete;
        RawOpaqueVector(RawOpaqueVector&&)      = delete;
        ~RawOpaqueVector() noexcept {}
    };
    static_assert(sizeof(RawOpaqueVector) == 24, "RawOpaqueVector must be 24 bytes");
    static_assert(
        !std::is_trivially_destructible_v<RawOpaqueVector>,
        "RawOpaqueVector must be non-trivially destructible for AAPCS64 x8 sret"
    );

    static constexpr size_t kMaxContainerKeepOpenHooks = 32;

    static AndroidGameRuntime& instance();

    AndroidGameRuntime(AndroidGameRuntime const&)            = delete;
    AndroidGameRuntime& operator=(AndroidGameRuntime const&) = delete;
    AndroidGameRuntime(AndroidGameRuntime&&)                 = delete;
    AndroidGameRuntime& operator=(AndroidGameRuntime&&)      = delete;

    bool               initialize();
    [[nodiscard]] bool flushGameThreadTasks(uint32_t timeoutMs = 1000);
    // On timeout the runtime stays stopped; retain callback owners and retry shutdown.
    [[nodiscard]] bool shutdown();
    [[nodiscard]] bool isInitialized() const;
    [[nodiscard]] bool isStopping() const;
    [[nodiscard]] bool isMcUpdateGraphicsHooked() const;
    [[nodiscard]] bool hasRetainedState() const noexcept;
    [[nodiscard]] bool waitForActiveDetours(int timeoutMs = 500) const noexcept;

    void setTickCallback(TickCallback cb);
    void setClientUpdateCallback(std::function<void()> cb);
    void setPacketRecordCallback(PacketRecordCallback cb);
    // Path and audio bytes are borrowed for the duration of the callback.
    bool setMemorySoundRecordCallback(MemorySoundRecordCallback cb);
    void setWorldExitCallback(WorldExitCallback cb);
    void setRecordingPacketsActive(bool active);
    void setReplayIsolation(bool active, bool worldJoined, bool suppressServerSubTick);
    [[nodiscard]] bool isReplayIsolationActive() const noexcept {
        return mReplayIsolationActive.load(std::memory_order_acquire);
    }

    [[nodiscard]] AndroidRuntimeStatus      status() const;
    [[nodiscard]] RuntimeCapabilityFlags    capabilityFlags() const;
    [[nodiscard]] AndroidGameAnchors const& anchors() const noexcept;
    [[nodiscard]] bool                      isInWorld() const noexcept;
    [[nodiscard]] bool                      canLaunchReplayWorld() const noexcept;
    [[nodiscard]] bool                      canChangeDimension() const noexcept;
    [[nodiscard]] bool                      isInServer() const noexcept;
    // On the game thread, covers remote server, local integrated server, and startup/teardown;
    // off-thread callers fall back to the cached remote-only flag.
    [[nodiscard]] bool                      isAnyServerActive() const noexcept;
    [[nodiscard]] bool                      isLeaveGameDone() const noexcept;
    [[nodiscard]] bool                      isPacketCaptureReady() const noexcept;
    [[nodiscard]] bool                      isPacketReplayReady() const noexcept;
    [[nodiscard]] uint64_t                  subChunkRequestCount() const noexcept {
        return mSubChunkRequestCount.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t updateTickCount() const noexcept { return mUpdateTicks.load(std::memory_order_acquire); }
    [[nodiscard]] std::filesystem::path worldsRootPath() const;
    [[nodiscard]] AndroidLivePose       readLivePose() const noexcept;
    void markLivePosePendingNativeRefresh() noexcept {
        std::lock_guard lock(mPoseMutex);
        mLivePoseAwaitingNative  = true;
        mLivePoseRefreshAfterSeq = mNativeUpdateSeq.load(std::memory_order_acquire);
        mLivePose.valid          = false;
        mLivePose.hasPosition    = false;
        mLivePose.hasRotation    = false;
    }
    [[nodiscard]] static bool observerRenderScoped() noexcept { return gActiveRenderPoseScope != nullptr; }
    static void commitObserverPark() noexcept {
        if (gActiveRenderPoseScope) gActiveRenderPoseScope->abandonRestore();
    }
    void resetTurnTrackingState() noexcept;
    [[nodiscard]] uint64_t              worldSessionId() const noexcept;
    [[nodiscard]] uint64_t              connectionId() const noexcept { return mConnectionId.load(std::memory_order_acquire); }
    [[nodiscard]] uint64_t              ensureConnectionId() noexcept;
    [[nodiscard]] ActiveWorldIdentity   activeWorldIdentity() const;
    [[nodiscard]] LocalIdentitySnapshot readLocalIdentity() const;
    [[nodiscard]] bool                  isClientTickReady() const noexcept;
    [[nodiscard]] bool                  hasIndependentClientTick() const noexcept {
        return mClientInstanceOnTickHooked.load(std::memory_order_acquire);
    }
    static constexpr uint8_t kTopScreenFlagPause            = 1u << 0;
    static constexpr uint8_t kTopScreenFlagNonHud           = 1u << 1;
    static constexpr uint8_t kTopScreenFlagNonEmpty         = 1u << 2;
    static constexpr uint8_t kTopScreenFlagReplayPoppable   = 1u << 3;
    static constexpr uint8_t kTopScreenFlagStartMenuOnStack = 1u << 4;

    // ::ui::SceneType::StartMenuScene alone. MultiControllerInputScene is shared with OreUI.
    static constexpr uint32_t kStartMenuScene = 0x10u;
    [[nodiscard]] std::optional<bool> isOnSceneStack(uint32_t sceneTypeMask) const noexcept;

    [[nodiscard]] std::string currentTopScreen() const;
    [[nodiscard]] uint8_t     topScreenFlags() const noexcept {
        return mTopScreenFlags.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool isTopScreenPause() const noexcept {
        return (topScreenFlags() & kTopScreenFlagPause) != 0;
    }
    [[nodiscard]] bool shouldSuppressOverlayForGameScreen() const noexcept {
        return (topScreenFlags() & kTopScreenFlagNonHud) != 0;
    }
    [[nodiscard]] bool                      hasScreenPreviewHooks() const noexcept;
    [[nodiscard]] bool                      isOnGameThread() const noexcept;
    // A non-explicit baseline (including -1) still masks the temporary native mode.
    [[nodiscard]] std::optional<int32_t>
    observerBaselineGameType(core::replay::ObserverOwnerIdentity const& current) const noexcept;
    bool                                    popTopScreenIfExpected(std::string_view expected);
    [[nodiscard]] bool                      hasBlockRaycastHooks() const noexcept;
    [[nodiscard]] std::optional<game::Vec3> clipCameraRay(game::Vec3 anchor, game::Vec3 target) const;
    [[nodiscard]] std::optional<std::array<int, 3>>
    pickBlock(std::array<float, 3> const& origin, std::array<float, 3> const& direction, float maxDistance) const;
    [[nodiscard]] std::string currentMajorLine() const;

    void enqueueGameThreadCallback(std::function<void()> fn);
    bool injectPacketOnGameThread(uint16_t packetId, std::string_view payload);

    [[nodiscard]] bool         isPacketCodecReady() const noexcept;
    [[nodiscard]] RawSharedPtr createNativePacket(uint16_t packetId) const noexcept;
    static void                releaseNativeSharedPtr(RawSharedPtr& sp) noexcept;
    [[nodiscard]] bool         readNativePacket(void* pkt, std::string_view payload) const noexcept;
    [[nodiscard]] std::string  writeNativePacket(void const* pkt) const;
    [[nodiscard]] void*        mcNewFn() const noexcept;
    [[nodiscard]] void*        mcDeleteFn() const noexcept;

    [[nodiscard]] bool resetMovementCorrection() noexcept;
    [[nodiscard]] int  localViewSampleRate() const noexcept;

    [[nodiscard]] bool hasChunkSourceBinding() const noexcept;
    [[nodiscard]] bool hasSubChunkRequestBinding() const noexcept;
    [[nodiscard]] bool hasChunkDirtyBinding() const noexcept;
    [[nodiscard]] bool hasResidentChunk(int32_t dimensionId, int32_t chunkX, int32_t chunkZ) const noexcept;
    [[nodiscard]] bool
    notifySubChunkRequestManager(int32_t dimensionId, int32_t chunkX, int32_t chunkZ, int8_t subChunkY);
    [[nodiscard]] bool markChunkDirty(int32_t dimensionId, int32_t chunkX, int32_t chunkZ);

    [[nodiscard]] bool hasRegistryBinding() const noexcept;
    [[nodiscard]] bool hasDimensionProfileBinding() const noexcept;
    [[nodiscard]] std::pair<int32_t, int32_t>
    readDimensionHeightRange(int32_t dimensionId, bool* outDegraded = nullptr) const noexcept;

    [[nodiscard]] bool hasWorldSnapshotBinding() const noexcept;
    [[nodiscard]] std::optional<game::Packet>
    serializeLiveLevelChunkPacket(int32_t dimensionId, int32_t chunkX, int32_t chunkZ) const;
    [[nodiscard]] std::vector<game::Packet>
    serializeLiveSubChunkPackets(int32_t dimensionId, int32_t chunkX, int32_t chunkZ) const;

    [[nodiscard]] bool                          hasActorEnumerationBinding() const noexcept;
    [[nodiscard]] std::vector<game::ActorState> enumerateLiveActorsOnGameThread(int32_t expectedDimensionId) const;
    [[nodiscard]] bool applyEntityMoveSampleOnGameThread(core::format::EntityMoveSample const& sample);
    [[nodiscard]] bool resetEntityInterpolationOnGameThread(uint64_t runtimeId);

    [[nodiscard]] bool hasPersistentBlockHooks() const noexcept;
    [[nodiscard]] bool hasPersistentItemHooks() const noexcept;
    [[nodiscard]] PersistentBlockApplyResult
                       applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& batch);
    [[nodiscard]] bool applyPersistentItemUpdateOnGameThread(core::format::PersistentItemUpdateEntry const& entry);

    struct PendingItemRegistry {
        uint64_t    generation{};
        std::string bytes;
    };

    void setReplayLaunchConfig(
        std::string startGame,
        std::string itemRegistry,
        std::string resourcePacksInfo,
        std::string resourcePackStack,
        bool        enableServerResourcePacks
    ) {
        std::shared_ptr<detail::ScopedMcSharedPtr> retiredStack;
        std::lock_guard registryLock(mRegistryMutex);
        std::lock_guard lock(mReplayLaunchMutex);
        auto packs = enableServerResourcePacks && !resourcePacksInfo.empty() && !resourcePackStack.empty()
            ? std::make_shared<ReplayPackSnapshot const>(ReplayPackSnapshot{
                  mReplayLaunchGeneration + 1, std::move(resourcePacksInfo), std::move(resourcePackStack)
              })
            : nullptr;
        auto startGameSnap = !startGame.empty()
            ? std::make_shared<ReplayStartGameSnapshot const>(
                  ReplayStartGameSnapshot{mReplayLaunchGeneration + 1, std::move(startGame)}
              )
            : nullptr;
        ++mReplayLaunchGeneration;
        mReplayLaunchActive              = true;
        mReplayEnableServerResourcePacks = enableServerResourcePacks;
        mReplayStartGame                 = std::move(startGameSnap);
        mReplayItemRegistryBytes         = std::move(itemRegistry);
        mReplayPacks                     = std::move(packs);
        resetCustomBlockState();
        retiredStack                     = std::move(mPendingReplayStack);
        mHasRecordedItemRegistry.store(!mReplayItemRegistryBytes.empty(), std::memory_order_release);
        mLoggedItemRegistrySubWarning.store(false, std::memory_order_release);
        mLoggedStartGameAnchorWarning.store(false, std::memory_order_release);
    }

    void clearReplayLaunchConfig() {
        std::shared_ptr<detail::ScopedMcSharedPtr> retiredStack;
        std::lock_guard registryLock(mRegistryMutex);
        std::lock_guard lock(mReplayLaunchMutex);
        ++mReplayLaunchGeneration;
        mReplayLaunchActive              = false;
        mReplayEnableServerResourcePacks = false;
        mReplayStartGame.reset();
        mReplayItemRegistryBytes.clear();
        mReplayPacks.reset();
        resetCustomBlockState();
        retiredStack = std::move(mPendingReplayStack);
        mHasRecordedItemRegistry.store(false, std::memory_order_release);
        mLoggedItemRegistrySubWarning.store(false, std::memory_order_release);
        mLoggedStartGameAnchorWarning.store(false, std::memory_order_release);
    }

    [[nodiscard]] bool hasRecordedItemRegistry() const noexcept {
        return mHasRecordedItemRegistry.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::optional<PendingItemRegistry> claimPendingItemRegistry() {
        std::lock_guard lock(mReplayLaunchMutex);
        if (!mReplayLaunchActive || mReplayItemRegistryBytes.empty()) return std::nullopt;
        return PendingItemRegistry{mReplayLaunchGeneration, std::exchange(mReplayItemRegistryBytes, {})};
    }

    void restorePendingItemRegistry(PendingItemRegistry pending) {
        if (pending.bytes.empty()) return;
        std::lock_guard lock(mReplayLaunchMutex);
        if (!mReplayLaunchActive || mReplayLaunchGeneration != pending.generation) return;
        if (!mReplayItemRegistryBytes.empty()) return;
        mReplayItemRegistryBytes = std::move(pending.bytes);
    }

    [[nodiscard]] bool takeStartGameAnchorWarningOnce() noexcept {
        return !mLoggedStartGameAnchorWarning.exchange(true, std::memory_order_acq_rel);
    }

    [[nodiscard]] bool hasRecordedStartGame() const noexcept {
        std::lock_guard lock(mReplayLaunchMutex);
        return mReplayLaunchActive && mReplayStartGame && !mStartGameDispatchBlocked;
    }
    void               beginRecordedCustomBlocks() noexcept;
    void               applyRecordedCustomBlocks(void* level = nullptr) noexcept;
    [[nodiscard]] bool hasPendingCustomBlocks() const noexcept {
        return mHasPendingCustomBlocks.load(std::memory_order_acquire);
    }

    using LaunchWorldCallback = std::function<void(bool, std::string)>;
    void launchReplayWorldAsync(std::string levelId, core::replay::ReplayWorldSpec spec, LaunchWorldCallback onResult);
    void cancelPendingWorldLaunch();
    void requestLeaveGameAsync();
    void
    deleteWorldAsync(std::string levelId, std::filesystem::path worldsRoot, std::function<void(bool ok)> onDone = {});

    void setCameraOverride(bool active, float x, float y, float z, float yaw, float pitch, float fov);
    void clearCameraOverride(
        game::Context*        context        = nullptr,
        game::ClearCameraMode mode           = game::ClearCameraMode::RestoreAndCancel,
        bool                  cancelObserver = true
    );

    [[nodiscard]] bool                                       setCameraRenderEnabled(bool enable);
    [[nodiscard]] bool                                       isCameraRenderInstalled() const noexcept;
    void                                                     setViewportDimensions(int width, int height) noexcept;
    [[nodiscard]] std::optional<keyframe::CameraRenderState> currentRendererCameraState() const;
    [[nodiscard]] std::optional<editor::graphics::RenderCameraProjection> currentRenderCameraProjection() const;
    void                                                                  useSubmittedCameraProjection();
    void                                                                  enqueueCurrentCameraProjection();

    void               setForceHideHud(bool hide) noexcept;
    [[nodiscard]] bool isForceHideHud() const noexcept;

    void               setHudVisibilityEnabled(bool enable);
    [[nodiscard]] bool isHudVisibilityEnabled() const noexcept;

    void               setRecordControlsEnabled(bool enable) noexcept;
    [[nodiscard]] bool isRecordControlsEnabled() const noexcept;

    void               setNativeUiCallbacks(NativeUiCallbacks callbacks);
    [[nodiscard]] bool isNativeUiHooked() const noexcept;
    [[nodiscard]] bool isPauseUiMissingAfterOpen() const noexcept;
    [[nodiscard]] bool isWorldEnvHooked() const noexcept;

    bool               setSolidSkyEnabled(bool enable);
    [[nodiscard]] bool isSolidSkyHooked() const noexcept;

    [[nodiscard]] bool hasSeekFreezeHooks() const noexcept;
    bool               setSeekFreezeEnabled(bool enable);
    [[nodiscard]] bool isSeekFreezeHooked() const noexcept;
    [[nodiscard]] bool isSeekDisplayFrozen() const noexcept;
    void               setSeekFreezeInputProvider(SeekFreezeInputProvider provider);

    bool               setExportClockHooksEnabled(bool enable);
    [[nodiscard]] bool isOfflineRenderClockAvailable() const noexcept;
    [[nodiscard]] bool isExportClockHooksInstalled() const noexcept;
    bool               beginOfflineTickGate();
    void               endOfflineTickGate();
    core::runtime::OfflineReplayTickRequestResult
                       requestOfflineReplayTick(core::runtime::OfflineReplayTickToken& token);
    [[nodiscard]] bool wasOfflineReplayTickCompleted(core::runtime::OfflineReplayTickToken token) const;
    [[nodiscard]] std::optional<core::runtime::OfflineReplayTickCompletion>
    getOfflineReplayTickCompletion(core::runtime::OfflineReplayTickToken token) const;
    [[nodiscard]] core::runtime::OfflineReplayTickPacing takeOfflineReplayTickPacing();
    void                                                 setAppliedReplayTickProvider(std::function<int()> provider);
    void                                                 grantPendingOfflineReplayTick();
    void                                                 endOfflineReplayTickGrant();
    void                                                 setExportThrottlingDisabled(bool disable);
    void setInterruptionInputState(bool uiVisible, bool gameInputCaptured) noexcept;
    void                                                 allowNextPauseMenu() noexcept;
    void                                                 clearAllowNextPauseMenu() noexcept;
    void                                                 requestNativePauseMenuOpen() noexcept;
    void                                                 flushPendingNativePauseMenu(void* ci) noexcept;
    void                                                 applyExportEcoMode(bool active) noexcept;
    void                                                 recoverEcoModeAfterInterruptedExport() noexcept;
    [[nodiscard]] bool                                   hasIdleGuardHooks() const noexcept;

    [[nodiscard]] bool configureExportRenderSize(uint32_t width, uint32_t height);
    void               restoreExportRenderSize();
    [[nodiscard]] bool isExportRenderSizeActive() const noexcept;
    [[nodiscard]] bool hasPendingExportViewportRestore() const noexcept;

    bool                   clearReplayParticlesOnGameThread() noexcept;
    bool                   setRenderChunkHooksEnabled(bool enable);
    [[nodiscard]] bool     isRenderChunkHooksInstalled() const noexcept;
    [[nodiscard]] uint64_t renderChunkRebuildCount() const noexcept;
    void                   clearRenderChunkMeshData(void* renderChunkShared) const noexcept;
    void                   resetRenderChunkGeometry(void* renderChunkGeometry) const noexcept;

    [[nodiscard]] SoundSystemFmodTargets soundSystemFmodTargets() const noexcept;
    bool                                 setFmodNrtHooksEnabled(bool enable);
    [[nodiscard]] bool                   isFmodNrtHooksInstalled() const noexcept;
    void                                 setFmodGateUpdateFloat(bool gate) noexcept;
    void                                 setFmodGateSystemUpdate(bool gate) noexcept;
    void                                 setFmodSkipStreamPauseWait(bool skip) noexcept;
    [[nodiscard]] void*                  currentSoundSystemFmod() const noexcept;
    [[nodiscard]] void*                  currentFmodSystem() const noexcept;
    [[nodiscard]] bool                   isSoundSystemFmodEnabled() const noexcept;
    bool                                 driveSoundSystemFmodUpdate(float dt) noexcept;
    int                                  driveFmodSystemUpdate() noexcept;

    bool                setEntityRenderHooksEnabled(bool enable);
    [[nodiscard]] bool  isEntityRenderHooksInstalled() const noexcept;
    [[nodiscard]] bool  isSubjectHidingInstalled() const noexcept;
    void                setEntityVisibility(core::replay::EntityVisibilityState state);
    void                clearEntityVisibility();
    void                setExportSubjectProvider(std::function<std::optional<int64_t>()> provider);
    void                setExportSubjectHidden(bool hidden);
    void                setFollowedSubjectHidden(int64_t uniqueId, uint64_t runtimeId, bool exportingNow = false);
    [[nodiscard]] bool  areReplayParticlesHidden() const noexcept;
    [[nodiscard]] void* getActorSpatialNetworkData(void const* actor) const noexcept;

    [[nodiscard]] bool    hasSubChunkDirectHooks() const noexcept;
    [[nodiscard]] int32_t subChunkStride() const noexcept;
    bool                  resetSubChunkLights(void* subChunk, bool resetBlockLight, bool resetSkyLight) const noexcept;
    bool resetSubChunk(void* subChunk, void const* block, bool resetBlockLight, bool resetSkyLight) const noexcept;
    bool setSubChunkBlocksToUniform(
        void*       subChunk,
        void const* block,
        bool        resetBlockLight,
        bool        resetSkyLight
    ) const noexcept;
    [[nodiscard]] void*     getLevelChunkSubChunk(void* levelChunk, int16_t absY) const noexcept;
    [[nodiscard]] bool      isSubChunkPlaceHolder(void* subChunk) const noexcept;
    [[nodiscard]] uintptr_t levelChunkDeserializeSubChunkFn() const noexcept;
    [[nodiscard]] uintptr_t levelChunkDeserializeBiomesFn() const noexcept;
    [[nodiscard]] uintptr_t levelChunkDeserializeBorderBlocksFn() const noexcept;

    [[nodiscard]] bool  hasResourcePackRepoHooks() const noexcept;
    [[nodiscard]] bool  areResourcePacksReady() const noexcept;
    [[nodiscard]] bool  isPackEmbeddingReady() const noexcept;
    [[nodiscard]] void* getResourcePackRepositoryOnGameThread() const noexcept;
    bool                refreshResourcePacksOnGameThread() const noexcept;
    bool                addWorldPackSourceOnGameThread(std::string_view worldPath) const noexcept;
    bool                addWorldResourcePacksOnGameThread(std::string_view worldPath) const noexcept;
    bool                removePacksLoadedFromWorldOnGameThread(std::string_view worldPath) const noexcept;
    [[nodiscard]] bool  mountReplayResourcePacks(std::filesystem::path const& replayFile);
    [[nodiscard]] bool  unmountReplayResourcePacks();

    [[nodiscard]] bool     isContainerKeepOpenAvailable() const noexcept;
    [[nodiscard]] bool     isContainerKeepOpenInstalled() const noexcept;
    [[nodiscard]] bool     setContainerKeepOpen(bool enable);
    void                   releaseContainerKeepOpen();
    [[nodiscard]] uint64_t containerKeepOpenOverrides() const noexcept;

    void beginOfflineRenderTime();
    void endOfflineRenderTime();
    void advanceOfflineRenderTime(exporting::OfflineRenderClockKind kind, float deltaTicks, bool firstRender);
    void finishOfflineRenderTime();
    void advanceOfflineRenderTimeForNativeFrame();
    void releaseOfflineRenderTimeHooks();

    void setThirdPerson(bool thirdPerson);
    void setSimPaused(bool paused);
    void setSimTimeScale(float scale);

    // Replay environment. Weather targets follow the observed local dimension.
    void applyWorldTimeAsync(int32_t ticks, EnvApplyCallback onComplete = {}, EnvironmentGuard const& guard = {});
    void setLevelSimPaused(bool paused);
    void pinWeatherAsync(
        float                   rain,
        float                   lightning,
        float                   fog,
        bool                    writeFog,
        EnvApplyCallback        onComplete = {},
        EnvironmentGuard const& guard      = {}
    );
    void
    setDaylightCycleStoppedAsync(bool stopped, EnvApplyCallback onComplete = {}, EnvironmentGuard const& guard = {});
    [[nodiscard]] int32_t readLocalDimensionId() const noexcept;
    // True only after readLocalDimensionId has returned >= 0 once in the current world session.
    [[nodiscard]] bool                        hasObservedLocalDimension() const noexcept;
    [[nodiscard]] bool                        isDimensionTransitionScreenVisible() const noexcept;
    [[nodiscard]] bool                        isWaitingForDimensionAck() const noexcept;
    [[nodiscard]] DimensionTransitionSnapshot readDimensionTransitionSnapshot() const noexcept;
    void               requestDimensionTeleport(DimensionTeleportRequest request, DimensionCompletion completion);
    void               cancelObserverServerTeleport(std::shared_ptr<std::atomic_bool> const& cancel) noexcept;
    [[nodiscard]] bool sendDimensionChangeAck();
    // Zero until the game thread observes a valid scale and reciprocal.
    [[nodiscard]] float gameGuiScale() const noexcept;

    bool         onClientInstanceUpdate(void* ci, bool a, bool b);
    void         onLevelTick(void* level);
    void         onServerLevelSubTick(void* serverLevel);
    void         onLoopbackSend(void* sender, void* packet);
    uint32_t     onMinecraftScreenControllerTick(void* controller);
    uint32_t     onStartMenuScreenControllerTick(void* controller);
    RawSharedPtr onCreatePacket(int packetId);
    void         onProxyHandle(void const* dispatcher, void const* netId, void* callback, RawSharedPtr* pktSp);
    bool         onOptionsGetHideHud(void* self);
    bool         onHudTouchControlsVisible(void* self);
    uint32_t     onScreenControllerHandleEvent(void* ctrl, void* screenEvent);
    bool         onScreenControllerBind4(
                void*       ctrl,
                void const* bindingName,
                uint32_t    bindingHash,
                void const* bindingNameOverride,
                void*       bag
            );
    uint32_t        onHudScreenControllerTick(void* ctrl);
    void            onLrcCameraPosUpdater(void* lrc, void* camState);
    float           onLrpGetFov(void* lrp, float alpha, bool applyEffects);
    float           onDimensionGetTimeOfDay(void* dim, int32_t time, float alpha);
    void            onLrpTickRain(void* lrp);
    void            onTheEndDimensionTick(void* dim);
    bool            onContainerIsStillValid(size_t index, void* ctrl);
    RawOpaqueVector onExtractRenderTextObjects(
        void*       self,
        void*       font,
        void*       tessellator,
        void*       actor,
        void const* str,
        RawVec3     camTargetPos,
        float       a,
        RawColor    color
    );
    void onScreenViewRender(void* screen, void* uiRenderContext);
    void onParticleEngineTick(void* engine, float deltaSeconds, bool paused);
    void* onSceneClearPassCreate(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6);
    void      onLrcRenderSky(void* arg0, void* arg1, void* arg2, void* arg3);
    void      onLrcRenderClouds(void* closure);
    void      onMcUpdateGraphics(void* mg, void const* ci, void const* timer);
    void      onGameRendererRenderCurrentFrame(void* gr, float partialTick);
    void      onClientInstanceOnTick(void* ci, int nTick = 0, int maxTick = 0);
    void      onTimerAdvanceTime(void* timer, float maxDelta, bool isSim);
    uintptr_t onRenderChunkEndRebuild(
        void*     renderChunkShared,
        uintptr_t a1,
        uintptr_t a2,
        uintptr_t a3,
        uintptr_t a4,
        uintptr_t a5,
        uintptr_t a6,
        uintptr_t a7
    );
    void      onSsfUpdate(void* ssf, float dt);
    bool      onSsfLoadFromMemory(void* ssf, void const* corePath, char const* data, uint64_t size);
    uint64_t onSsfPlayAt(
        void* ssf, void const* soundPath, void const* soundEvent, void const* eventName, uint64_t soundHandle,
        float x, float y, float z, float volume, float pitch, bool is3D, float minDistance, float maxDistance,
        bool useLegacyMaxDistance, bool isTTS, SsfServerSoundHandleOpt serverSoundHandle, int32_t loopCount,
        float volumeBase
    );
    int       onSsfUpdateThunk(void* ssf);
    uintptr_t onSsfStreamPause(void* ssf, uintptr_t a1, uintptr_t a2, uintptr_t a3);
    void      onActorRenderDispatcherRender6(
             void*       self,
             void*       ctx,
             void*       actor,
             void const* cameraTargetPos,
             void const* pos,
             void const* rot,
             bool        ignoreLighting
         );
    void onActorRenderDispatcherRender5(
        void*       self,
        void*       ctx,
        void*       actor,
        void const* pos,
        void const* rot,
        bool        ignoreLighting
    );
    void onActorRenderDispatcherRender3(void* self, void* ctx, void* actor, bool ignoreLighting);

private:
    [[nodiscard]] static uint64_t observerRuntimeId(void* player) noexcept;
    bool emitClientTick(bool authorized);
    AndroidGameRuntime();
    ~AndroidGameRuntime();

    struct HookOwner;
    struct PackOwnership;
    struct ProxyRegistry;

    static constexpr size_t kNetworkIdentifierBytes = 0xb0;

    struct CameraOverrideState {
        bool  active{false};
        float x{0.0f};
        float y{70.0f};
        float z{0.0f};
        float yaw{0.0f};
        float pitch{0.0f};
        float fov{70.0f};
    };

    struct GameTask {
        std::function<void(void* ci)> run;
        bool                          notifyOnDiscard{false};
        uint64_t                      serial{};

        // World launches and environment writes complete with failure on a null client.
        void discard() noexcept {
            try {
                if (notifyOnDiscard && run) run(nullptr);
            } catch (...) {
                // A failing completion must not prevent settlement of the remaining queue.
            }
        }
    };
    void enqueueGameTask(std::function<void(void* ci)> fn, bool notifyOnDiscard = false, bool protect = false);
    struct RawWeakPtr {
        void* ptr{nullptr};
        void* ctrl{nullptr};
    };
    static_assert(sizeof(RawWeakPtr) == 16);
    class ScopedCapturedItemRegistry;
    class ScopedObserverRenderPose {
    public:
        ScopedObserverRenderPose(
            AndroidGameRuntime& rt, void* ci, std::optional<keyframe::CameraRenderState> const& pose
        ) noexcept;
        ~ScopedObserverRenderPose();
        ScopedObserverRenderPose(ScopedObserverRenderPose const&)            = delete;
        ScopedObserverRenderPose& operator=(ScopedObserverRenderPose const&) = delete;
        void abandonRestore() noexcept {
            for (auto* scope = this; scope; scope = scope->mPrev) scope->mCommitted = true;
        }
        [[nodiscard]] bool committed() const noexcept { return mCommitted; }

    private:
        ScopedObserverRenderPose* mPrev{};
        bool                      mPinned{};
        bool                      mCommitted{};
    };
    inline static thread_local ScopedObserverRenderPose* gActiveRenderPoseScope = nullptr;
    class ScopedEntityRenderPose {
    public:
        ScopedEntityRenderPose(
            AndroidGameRuntime&                                  rt,
            void*                                                ci,
            std::optional<core::replay::ReplaySampleTime> const& entityTime,
            bool                                                 paused,
            core::replay::EntityPoseSampler const&                sampler
        );
        ~ScopedEntityRenderPose();
        ScopedEntityRenderPose(ScopedEntityRenderPose const&)            = delete;
        ScopedEntityRenderPose& operator=(ScopedEntityRenderPose const&) = delete;

    private:
        struct SavedPoses;
        std::unique_ptr<SavedPoses> mSaved;
    };
    void captureItemRegistryOnGameThread() noexcept;
    void releaseCapturedItemRegistry() noexcept;
    void drainGameTasks(void* ci);
    void applyExportThrottling(void* ci);
    // Game thread only. Reads the WeakRef sret and discards it; the control block is not released.
    [[nodiscard]] bool passesWorldWriteGuardOnGameThread(EnvironmentGuard const& guard, void* level) const;
    [[nodiscard]] bool pinWeatherOnGameThread(void* level, float rain, float lightning) noexcept;
    void*              pollTopScreenName(void* ci);
    void*              localBlockSourceOnGameThread() const;
    bool               syncMcUpdateGraphicsHookLocked();
    struct CameraRay {
        game::Vec3 anchor, target;
    };
    std::optional<float> clipDistanceOnGameThread(CameraRay const& ray) const;
    void                 processPendingCameraRay();
    struct BlockPickRequest {
        uint64_t             token{0};
        std::array<float, 3> origin{0.0f, 0.0f, 0.0f};
        std::array<float, 3> direction{0.0f, 0.0f, 0.0f};
        float                maxDistance{0.0f};
    };
    std::optional<std::array<int, 3>> pickBlockOnGameThread(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) const;
    void processPendingBlockPick();
    void clearBlockPickState();
    bool publishPacket(uint16_t id, game::PacketDirection direction, std::string_view payload, void const* packet);
    struct PendingDimensionTeleport {
        DimensionTeleportRequest request;
        DimensionCompletion      completion;
        std::array<uint64_t, 2>  uuid;
        int32_t                  fromDim;
        void*                    serverLevel;
    };
    void updateLocalDimensionSnapshot(void* ci) noexcept;
    void clearDimensionRuntime(bool endSession);
    bool executeDimensionTeleport(void* serverLevel, PendingDimensionTeleport const& task);
    void refreshGameGuiScale(void* ci) noexcept;
    void captureWorldsBasePath(void* mg, AndroidGameAnchors const& anchors);
    void const*        getOrCreateProxyDispatcher(void const* origHandler);
    uintptr_t          getOrCreateProxyPacketVtable(uintptr_t origVtable);
    void               clearCapturedNetworkState();
    void               captureScreenModelFromController(void* ctrl, char const* source) noexcept;
    void               leavePauseScreen(void* ctrl) noexcept;
    void               captureSoundSystemFmod(void* ssf) noexcept;
    bool               installContainerKeepOpenLocked();
    void               releaseContainerKeepOpenLocked();
    [[nodiscard]] bool isActorFilteredOut(void const* actor) const noexcept;
    struct HiddenIdentity {
        int64_t  uniqueId{};
        uint64_t runtimeId{};
    };
    [[nodiscard]] HiddenIdentity hiddenSubject() const noexcept;
    [[nodiscard]] void* findActorByHiddenIdentity(void* ci, HiddenIdentity id);
    struct ScopedHiddenSubjectFlags {
        ScopedHiddenSubjectFlags(AndroidGameRuntime& rt, void* ci);
        ~ScopedHiddenSubjectFlags();
        ScopedHiddenSubjectFlags(ScopedHiddenSubjectFlags const&) = delete;
        ScopedHiddenSubjectFlags& operator=(ScopedHiddenSubjectFlags const&) = delete;

        void* context{};
        void (*setFlag)(void*, int, bool){};
        bool invisible{};
        bool hiddenWhenInvisible{};
    };
    [[nodiscard]] bool isSpectatorPlayer(uintptr_t actorAddr) const noexcept;
    [[nodiscard]] bool
         applyWorldResourcePacksOnGameThread(std::string_view worldPath, bool refreshPacks) const noexcept;
    bool runOnGameThreadSync(std::function<bool()> fn);
    [[nodiscard]] bool unmountReplayResourcePacksLocked();

    std::unique_ptr<HookOwner>     mHookOwner;
    std::unique_ptr<ProxyRegistry> mProxyRegistry;

    mutable std::mutex mLifecycleMutex;
    bool               mInitialized{false};
    AndroidGameAnchors mAnchors{};
    AndroidGameAnchors mDetourAnchors{};
    int32_t            mCiSceneStackOff{-1};

    std::atomic<bool>                       mStopping{false};
    std::atomic<int>                        mActiveDetours{0};
    std::atomic<bool>                       mUpdateHooked{false};
    std::atomic<bool>                       mLevelTickHooked{false};
    std::atomic<bool>                       mLoopbackSendHooked{false};
    std::atomic<bool>                       mMscTickHooked{false};
    std::atomic<bool>                       mSmscTickHooked{false};
    std::atomic<bool>                       mServerSubTickHooked{false};
    std::atomic<bool>                       mCreatePacketHooked{false};
    std::atomic<bool>                       mOptionsGetHideHudHooked{false};
    std::atomic<bool>                       mScHandleEventHooked{false};
    std::atomic<bool>                       mScBindHooked{false};
    std::atomic<bool>                       mHscTickHooked{false};
    std::atomic<bool>                       mLrcCameraPosUpdaterHooked{false};
    std::atomic<bool>                       mLrpGetFovHooked{false};
    std::atomic<bool>                       mDimensionGetTimeOfDayHooked{false};
    std::atomic<bool>                       mLrpTickRainHooked{false};
    std::atomic<bool>                       mTheEndDimensionTickHooked{false};
    std::atomic<bool>                       mNativeUiHooked{false};
    std::atomic<bool>                       mPauseScreenSeen{false};
    std::atomic<bool>                       mPauseControlsBound{false};
    std::atomic<bool>                       mForceHideHud{false};
    std::atomic<bool>                       mHasWorldLaunchHooks{false};
    std::atomic<bool>                       mHasPacketReplayHooks{false};
    std::atomic<bool>                       mInWorld{false};
    std::atomic<bool>                       mInServer{false}; // Remote connection only; local worlds use mInWorld.
    std::atomic<bool>                       mIsLeaveGameDone{true};
    std::atomic<bool>                       mWorldsPathCaptured{false};
    std::atomic<bool>                       mRecordingPacketsActive{false};
    std::atomic<bool>                       mReplayIsolationActive{false};
    std::atomic<bool>                       mReplayWorldJoined{false};
    std::atomic<bool>                       mSuppressServerSubTick{false};
    std::atomic<bool>                       mHasServerNetId{false};
    std::atomic<void*>                      mClientInstance{nullptr};
    std::atomic<float>                      mGameGuiScale{0.0f};
    std::atomic<void*>                      mScreenModel{nullptr};
    std::atomic<void*>                      mClientNetworkHandler{nullptr};
    std::atomic<void*>                      mInjectingPacket{nullptr};
    void*                                   mOrigUpdate{nullptr};
    void*                                   mOrigLevelTick{nullptr};
    void*                                   mOrigServerLevelSubTick{nullptr};
    void*                                   mOrigLoopbackSend{nullptr};
    void*                                   mOrigMscTick{nullptr};
    void*                                   mOrigSmscTick{nullptr};
    void*                                   mOrigCreatePacket{nullptr};
    void*                                   mOrigOptionsGetHideHud{nullptr};
    void*                                   mOrigHudTouchControlsVisible{nullptr};
    void*                                   mOrigScHandleEvent{nullptr};
    void*                                   mOrigScBind4{nullptr};
    void*                                   mOrigHscTick{nullptr};
    void*                                   mOrigLrcCameraPosUpdater{nullptr};
    void*                                   mOrigLrpGetFov{nullptr};
    void*                                   mOrigDimensionGetTimeOfDay{nullptr};
    void*                                   mOrigLrpTickRain{nullptr};
    void*                                   mOrigTheEndDimensionTick{nullptr};
    std::atomic<void*>                      mMcNewFn{nullptr};
    std::atomic<void*>                      mMcDeleteFn{nullptr};
    std::atomic<std::thread::id>            mGameThreadId{};
    std::atomic<bool>                       mInGameUpdate{false};
    mutable std::mutex                      mItemRegistryMutex;
    RawWeakPtr                              mCapturedItemRegistry{};
    std::atomic<bool>                       mLoggedItemRegistryCapture{false};
    std::atomic<bool>                       mInClientInstanceUpdate{false};
    std::atomic<uint64_t>                   mUpdateTicks{0};
    std::atomic<uint64_t>                   mLevelTicks{0};
    std::atomic<uint64_t>                   mLaunchGeneration{0};
    std::atomic<uint64_t>                   mWorldSessionId{0};
    std::atomic<uint64_t>                   mWorldSessionCounter{0};
    std::atomic<uint64_t>                   mConnectionId{0};
    std::atomic<uint64_t>                   mConnectionCounter{0};
    std::atomic<void*>                      mClientLevel{nullptr};
    std::atomic<void*>                      mServerLevelAtomic{nullptr};
    std::mutex                              mTickDedupMutex;
    core::recording::ClientTickDeduplicator mClientTickDeduplicator;
    std::atomic<uint64_t>                   mObservedPackets{0};
    std::atomic<uint32_t>                   mPacketsSinceTick{0};
    std::atomic<uint64_t>                   mInjectReadFailCount{0};
    std::atomic<uint64_t>                   mSubChunkRequestCount{0};
    std::atomic<uint64_t>                   mDroppedLocalFullChunkCount{0};
    std::atomic<bool>                       mLoggedFirstInjectFullChunk{false};
    std::atomic<bool>                       mLoggedFirstInjectSubChunk{false};
    std::atomic<bool>                       mLoggedFirstSubChunkReqBytes{false};
    std::atomic<bool>                       mLoggedWorldTimeUnresolved{false};
    std::atomic<bool>                       mLoggedWeatherPinUnresolved{false};
    std::atomic<bool>                       mLoggedDaylightStopUnresolved{false};
    std::atomic<bool>                       mLoggedDimensionId{false};
    std::atomic<bool>                       mLoggedDimensionProbe{false};
    // Game-thread only. First Actor base address logged per world entry, and the last update tick a
    // not-ready probe stage was logged (one line per second of frames, no sleep).
    bool     mLoggedDimensionProbeBase = false;
    uint64_t mDimensionProbeLogTick    = 0;

    // Game-thread snapshot of the local dimension id. readLocalDimensionId() is noexcept and
    // called from the replay tick thread, which must not chase live WeakRefs.
    std::atomic<int32_t> mLocalDimensionId{-1};
    std::atomic<int32_t> mLocalGameType{-1};
    // Stays false until a real id is published, then true until the world is left or reset.
    LocalDimensionReadLatch                 mLocalDimensionReadLatch{};
    std::atomic<bool>                       mDimensionTransitionScreen{false};
    mutable std::mutex                      mDimensionMutex;
    std::mutex                              mObserverTeleportExecMutex;
    std::string                             mObservedLevelId;
    std::string                             mObservedWorldName;
    bool                                    mClientAvailable{false};
    bool                                    mLocalPlayerAvailable{false};
    std::atomic<bool>                       mLocalDimensionWaitingForAck{false};
    uint64_t                                mLocalIdentityWorldSessionId{0};
    std::optional<int64_t>                  mLocalPlayerUniqueId;
    uint64_t                                mLocalPlayerRuntimeId{0};
    std::array<uint64_t, 2>                 mLocalPlayerUuid{};
    void*                                   mServerLevel{nullptr};
    void*                                   mLoopbackSender{nullptr};
    uint64_t                                mDimensionRequestSerial{0};
    std::optional<PendingDimensionTeleport> mPendingDimensionTeleport;

    std::mutex               mPendingSubChunkRequestsMutex;
    std::vector<std::string> mPendingSubChunkRequests;

    std::atomic<uint64_t> mNativeUpdateSeq{0};

    mutable std::mutex mPoseMutex;
    AndroidLivePose    mLivePose{};
    bool               mLivePoseAwaitingNative{false};
    uint64_t           mLivePoseRefreshAfterSeq{0};

    mutable std::mutex    mOverrideMutex;
    std::atomic<bool>     mCameraOverrideActive{false};
    std::atomic<uint64_t> mTurnResetSeq{0};
    CameraOverrideState   mCameraOverride{};

    std::atomic<bool>                          mCameraRenderEnabled{true};
    std::atomic<int>                           mViewportWidth{0};
    std::atomic<int>                           mViewportHeight{0};
    std::atomic<float>                         mLastEffectiveFov{core::camera::kDefaultCameraFov};
    mutable std::mutex                         mCameraProjectionMutex;
    std::optional<keyframe::CameraRenderState> mRendererCameraState;
    core::camera::CameraProjectionQueue<editor::graphics::RenderCameraProjection> mProjectionQueue;

    // Game-thread-only turn tracking state for LocalPlayer::applyTurnDelta cadence control.
    bool     mTurnTickWatchActive{false};
    bool     mTurnTrackValid{false};
    uint64_t mTurnTrackLastResetSeq{0};
    uint64_t mTurnLastSeenLevelTick{0};
    uint32_t mTurnFramesWithoutLevelTick{0};
    float    mTurnTrackTargetYaw{0.0f};
    float    mTurnTrackTargetPitch{0.0f};

    mutable std::mutex   mScreenMutex;
    std::string          mTopScreen;
    std::atomic<uint8_t> mTopScreenFlags{0};

    mutable std::mutex                    mRayMutex;
    mutable std::optional<CameraRay>      mPendingRay;
    CameraRay                             mCachedRay{};
    std::optional<float>                  mCachedClipDistance;
    std::chrono::steady_clock::time_point mCachedRayTime{};

    mutable std::mutex                                  mBlockPickMutex;
    std::optional<BlockPickRequest>                     mPendingBlockPick;
    uint64_t                                            mInProgressBlockPickToken{0};
    std::unordered_map<uint64_t, game::BlockPickResult> mCompletedBlockPick;

    mutable std::mutex    mWorldsPathMutex;
    std::filesystem::path mWorldsBasePath;

    mutable std::mutex                           mNetCaptureMutex;
    std::array<uint8_t, kNetworkIdentifierBytes> mCapturedServerNetId{};

    std::mutex           mTaskMutex;
    std::queue<GameTask> mGameTasks;
    uint64_t             mLastTaskSerial{};
    uint64_t             mProtectedThrough{};
    size_t               mRunningGameTasks{};

    std::mutex            mTickCallbackMutex;
    TickCallback          mTickCallback;
    std::function<void()> mClientUpdateCallback;

    std::mutex                mPacketRecordCallbackMutex;
    PacketRecordCallback      mPacketRecordCallback;
    std::mutex                mMemorySoundRecordMutex;
    MemorySoundRecordCallback mMemorySoundRecordCallback;
    struct PendingMemorySound {
        void*                system{};
        uint64_t             session{};
        std::string          path;
        std::vector<uint8_t> bytes;
    };
    std::deque<PendingMemorySound> mPendingMemorySounds;
    std::atomic<bool>         mSsfLoadFromMemoryHooked{false};
    void*                     mOrigSsfLoadFromMemory{nullptr};
    std::atomic<bool>         mSsfPlayAtHooked{false};
    void*                     mOrigSsfPlayAt{nullptr};

    std::mutex        mWorldExitCallbackMutex;
    WorldExitCallback mWorldExitCallback;

    mutable std::mutex    mWorldEntitiesProviderMutex;
    WorldEntitiesProvider mWorldEntitiesProvider;

    mutable std::mutex mNativeUiCallbacksMutex;
    NativeUiCallbacks  mNativeUiCallbacks{};
    bool               mHasLastHudSig{false};
    uint64_t           mLastHudSig{0};

    std::mutex        mHudVisibilityMutex;
    std::atomic<bool> mHudVisibilityEnabled{true};
    std::atomic<bool> mRecordControlsEnabled{true};
    std::atomic<bool> mNameTagHooked{false};
    void*             mOrigExtractRenderTextObjects{nullptr};

    std::mutex                                        mContainerKeepOpenMutex;
    std::array<void*, kMaxContainerKeepOpenHooks>     mOrigContainerIsStillValid{};
    std::array<uintptr_t, kMaxContainerKeepOpenHooks> mHookedContainerIsStillValidVa{};
    size_t                                            mContainerKeepOpenHookCount{0};
    std::atomic<bool>                                 mContainerKeepOpenEnabled{false};
    std::atomic<bool>                                 mContainerKeepOpenHooked{false};
    std::atomic<uint64_t>                             mContainerKeepOpenOverrides{0};

    std::mutex                        mOfflineRenderTimeMutex;
    exporting::OfflineRenderTimeState mOfflineRenderTimeState;
    std::atomic<bool>                 mScreenViewRenderHooked{false};
    std::atomic<bool>                 mParticleEngineTickHooked{false};
    void*                             mOrigScreenViewRender{nullptr};
    void*                             mOrigParticleEngineTick{nullptr};

    std::mutex        mSolidSkyMutex;
    std::atomic<bool> mSolidSkyHooked{false};
    std::atomic<bool> mSceneClearPassCreateHooked{false};
    std::atomic<bool> mLrcRenderSkyHooked{false};
    std::atomic<bool> mLrcRenderCloudsHooked{false};
    void*             mOrigSceneClearPassCreate{nullptr};
    void*             mOrigLrcRenderSky{nullptr};
    void*             mOrigLrcRenderClouds{nullptr};

    void        onBgfxGlSubmit(void* self, void* renderFrame, void* clearQuad, void* textBlitter);
    static void bgfxGlSubmitDetour(void* self, void* renderFrame, void* clearQuad, void* textBlitter);
    void        onBgfxGlContextResize(void* glctx, uint32_t w, uint32_t h, uint32_t flags);
    static void bgfxGlContextResizeDetour(void* glctx, uint32_t w, uint32_t h, uint32_t flags);
    void        applyExportViewport(void* ci, uint32_t width, uint32_t height);
    void        reapplyExportViewportOnGameThread(void* ci);

    struct AndroidViewportInfo {
        float sizeX, sizeY, offsetX, offsetY, minDepth, maxDepth;
    };
    static_assert(sizeof(AndroidViewportInfo) == 24);
    AndroidViewportInfo mSavedExportViewport{};
    int                 mExportRestoreWidth{0};
    int                 mExportRestoreHeight{0};
    std::atomic<bool>   mExportViewportSaved{false};

    std::mutex            mBgfxResizeMutex;
    std::atomic<bool>     mBgfxResizeHooked{false};
    std::atomic<bool>     mBgfxGlContextResizeHooked{false};
    std::atomic<bool>     mSuppressGlContextResize{false};
    std::atomic<bool>     mExportRenderRestorePending{false};
    std::atomic<bool>     mExportFboReleasePending{false};
    std::atomic<uint32_t> mExportRestoreSuppressFrames{0};
    std::atomic<uint32_t> mLastExportSubmitFrameW{0};
    std::atomic<uint32_t> mLastExportSubmitFrameH{0};
    std::atomic<bool>     mExportFboWarned{false};
    std::atomic<uint32_t> mExportRenderWidth{0};
    std::atomic<uint32_t> mExportRenderHeight{0};
    void*                 mOrigBgfxGlSubmit{nullptr};
    void*                 mOrigBgfxGlContextResize{nullptr};

    struct SavedExportThrottling {
        bool    saved{false};
        bool    ciSaved{false};
        uint8_t ciEnabled{0};
        int32_t ciTickFreq{0};
        float   ciRenderFreq{0.0f};
        bool    grSaved{false};
        void*   grPtr{nullptr};
        uint8_t grLowFreqUI{0};
    };

    std::mutex                         mExportClockMutex;
    std::atomic<bool>                  mSeekFreezeHookEnabled{false};
    std::mutex                         mSeekFreezeMutex;
    SeekFreezeInputProvider            mSeekFreezeInputProvider;
    core::replay::SeekFreezeController mSeekFreezeController;
    std::atomic<bool>                  mMcUpdateGraphicsHooked{false};
    std::atomic<bool>                  mTimerAdvanceTimeHooked{false};
    std::atomic<bool>                  mClientInstanceOnTickHooked{false};
    std::atomic<bool>                  mGameRendererRenderCurrentFrameHooked{false};
    std::atomic<bool>                  mExportClockHooked{false};
    void*                              mOrigMcUpdateGraphics{nullptr};
    void*                              mOrigTimerAdvanceTime{nullptr};
    void*                              mOrigClientInstanceOnTick{nullptr};
    void*                              mOrigGameRendererRenderCurrentFrame{nullptr};
    std::atomic<void*>                 mGameRenderer{nullptr};
    std::atomic<int>                   mUpdateGraphicsDepth{0};

    mutable std::mutex             mOfflineTickGateMutex;
    core::runtime::OfflineTickGate mOfflineTickGate;
    std::atomic<bool>              mOfflineTickGrantActive{false};
    std::atomic<bool>              mOfflineTickGrantConsumed{false};
    mutable std::mutex             mAppliedReplayTickProviderMutex;
    std::function<int()>           mAppliedReplayTickProvider;

    // Serialize queued changes with the final restore before the update hook is removed.
    std::mutex            mExportThrottleMutex;
    bool                  mExportThrottleClosing{false};
    bool                  mExportThrottleRequested{false};
    SavedExportThrottling mSavedExportThrottling{};

    std::mutex            mRenderChunkMutex;
    std::atomic<bool>     mRenderChunkHooked{false};
    std::atomic<uint64_t> mRenderChunkRebuildCount{0};
    void*                 mOrigRenderChunkEndRebuild{nullptr};

    std::mutex         mFmodNrtMutex;
    std::atomic<bool>  mSsfUpdateHooked{false};
    std::atomic<bool>  mSsfUpdateThunkHooked{false};
    std::atomic<bool>  mSsfStreamPauseHooked{false};
    std::atomic<bool>  mFmodNrtHooked{false};
    std::atomic<bool>  mFmodGateUpdateFloat{false};
    std::atomic<bool>  mFmodGateSystemUpdate{false};
    std::atomic<bool>  mFmodSkipStreamPauseWait{false};
    std::atomic<void*> mSoundSystemFmod{nullptr};
    std::atomic<void*> mFmodSystem{nullptr};
    void*              mOrigSsfUpdate{nullptr};
    void*              mOrigSsfUpdateThunk{nullptr};
    void*              mOrigSsfStreamPause{nullptr};

    std::mutex                              mEntityRenderMutex;
    std::atomic<bool>                       mEntityRender6Hooked{false};
    std::atomic<bool>                       mEntityRender5Hooked{false};
    std::atomic<bool>                       mEntityRender3Hooked{false};
    std::atomic<bool>                       mEntityRenderHooked{false};
    void*                                   mOrigActorRenderDispatcherRender6{nullptr};
    void*                                   mOrigActorRenderDispatcherRender5{nullptr};
    void*                                   mOrigActorRenderDispatcherRender3{nullptr};
    mutable std::shared_mutex               mEntityVisibilityMutex;
    std::function<std::optional<int64_t>()> mExportSubjectProvider;
    uint64_t                                mExportSubjectRevision{};
    bool                                    mExportPresentationActive{};
    std::atomic<int64_t>                    mExportHiddenUniqueId{0};
    std::atomic<uint64_t>                   mExportHiddenRuntimeId{0};
    std::atomic<int64_t>                    mFollowedHiddenUniqueId{0};
    std::atomic<uint64_t>                   mFollowedHiddenRuntimeId{0};
    core::replay::EntityVisibilityState     mEntityVisibility{};
    std::atomic<bool>                       mEntityVisibilityFiltersActors{false};
    std::atomic<bool>                       mEntityVisibilityHideParticles{false};

    std::atomic<bool>              mResourcePackRepoReady{false};
    mutable std::mutex             mResourcePackMutex;
    std::unique_ptr<PackOwnership> mPackOwnership;
    std::filesystem::path          mActivePackMountDir;
    std::filesystem::path          mActivePackSharedTempDir;

    // Always acquire registry before launch when both are needed. Native calls can reenter
    // on this thread; never hold the launch mutex across them.
    std::recursive_mutex mRegistryMutex;
    enum class BlockPhase { Idle, Pending, Applying, Applied, Failed };
    BlockPhase mBlockPhase{BlockPhase::Idle};
    bool       mStartGameDispatchBlocked{false}; // protected by mReplayLaunchMutex

    void resetCustomBlockState() noexcept { // both locks held
        mBlockPhase               = BlockPhase::Idle;
        mStartGameDispatchBlocked = false;
        mHasPendingCustomBlocks.store(false, std::memory_order_release);
    }

    mutable std::mutex mReplayLaunchMutex;
    uint64_t           mReplayLaunchGeneration{0};
    bool               mReplayLaunchActive{false};
    bool               mReplayEnableServerResourcePacks{false};
    struct ReplayStartGameSnapshot {
        uint64_t    generation{};
        std::string bytes;
    };
    std::shared_ptr<ReplayStartGameSnapshot const> mReplayStartGame;
    std::string                                    mReplayItemRegistryBytes;
    struct ReplayPackSnapshot {
        uint64_t    generation;
        std::string info;
        std::string stack;
    };
    std::shared_ptr<ReplayPackSnapshot const>  mReplayPacks;
    std::shared_ptr<detail::ScopedMcSharedPtr> mPendingReplayStack;
    std::atomic<bool>                          mHasRecordedItemRegistry{false};
    std::atomic<bool>                          mHasPendingCustomBlocks{false};
    std::atomic<bool>                          mLoggedItemRegistrySubWarning{false};
    std::atomic<bool>                          mLoggedStartGameAnchorWarning{false};
};

} // namespace playback::platform::android
