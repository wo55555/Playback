#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/ReplayDimensionCoordinator.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayScoreboardTracker.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/replay/ReplaySeekDeferralState.h"
#include "playback/core/replay/TerrainChunkInjectionPlan.h"
#include "playback/core/replay/WorldEnvironmentApplier.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/integration/CompatClock.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/ports/IReplayBackend.h"
#include "playback/ports/IReplaySession.h"
#include "playback/replay/WindowsReplayHookBridge.h"
#include "playback/state/editing/models/MathTypes.h"
#include "playback/state/editing/models/SceneVisibility.h"
#include "playback/visuals/ReplayEntityInterpolator.h"

#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/legacy/ActorUniqueID.h"
#include "mc/world/level/ChunkPos.h"
#include "mc/world/level/dimension/DimensionDefinitionGroup.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class Actor;
class ClientInstance;
class CompoundTag;
class Dimension;
class ItemRegistryPacket;
class LegacyClientNetworkHandler;
class Level;
class LevelChunk;
class LevelChunkPacket;
class MinecraftScreenModel;
class Packet;
class Player;
class ResourcePackStackPacket;
class ResourcePacksInfoPacket;
class SerializedSkinRef;
class StartGamePacket;
struct DimensionArguments;
#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
struct ServerBlockProperty;
#endif
enum class MinecraftPacketIds : int;

namespace playback::core::replay {
class ReplayEngine;
}

namespace playback::ports {
class IWorldEnvironment;
}

namespace playback::platform::windows::replay {

struct FollowedHudMirror;
struct ReplayHotbarStore;
class WindowsReplayWorldEnv;

#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
using RecordedBlockProperty = ServerBlockProperty;
#else
using RecordedBlockProperty = std::pair<std::string, CompoundTag>;
#endif

using SteadyTimePoint = std::chrono::steady_clock::time_point;

// None: no camera track under the playhead. Keyframe: a keyframe track drives the camera. Person: a first- or
// third-person track follows its subject.
enum class PreviewShotMode : uint8_t { None, Keyframe, Person };

// Per-actor limb-swing state advanced once per replay tick so native client ticks cannot zero mWalkAnimSpeed
// between replay ticks (especially during slow motion, pause, or before movement packets apply).
struct ReplayWalkAnimationState {
    float speedOld{0.0f};
    float speedNew{0.0f};
    float pos{0.0f};
    int   lastTick{-1};
};

class WindowsReplayBackend final : public ports::IReplayBackend, public playback::replay::IWindowsReplayHookBridge {
    // Reads the player, environment state, and weather-prime flag. Defined in WindowsReplayWorldEnv.h.
    friend class WindowsReplayWorldEnv;

public:
    WindowsReplayBackend();
    ~WindowsReplayBackend() override;

    WindowsReplayBackend(WindowsReplayBackend const&)            = delete;
    WindowsReplayBackend& operator=(WindowsReplayBackend const&) = delete;
    WindowsReplayBackend(WindowsReplayBackend&&)                 = delete;
    WindowsReplayBackend& operator=(WindowsReplayBackend&&)      = delete;

    void bindSession(ports::IReplaySession* session, core::replay::ReplayEngine* engine) noexcept;

    [[nodiscard]] static bool isReplayLevel(Level const& level);

    // =========================================================================
    // ports::IReplayBackend overrides
    // =========================================================================

    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override;
    void                                           setUsingPersistentChunks(bool enabled) override;
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override;

    // World lifecycle & reload
    [[nodiscard]] bool enterReplayWorld(core::replay::ReplayWorldSpec const& spec, std::string* error) override;
    void               leaveReplayWorld() override;
    [[nodiscard]] ports::ReplayWorldState worldState() const override;
    [[nodiscard]] bool
    onArchiveOpened(ports::ReplayArchiveContext const& context, std::string* error = nullptr) override;
    [[nodiscard]] bool hasPendingReload() const noexcept override { return mPendingReload.has_value(); }
    [[nodiscard]] bool replayHasServerResourcePacks() const noexcept { return mReplayHasServerResourcePacks; }
    [[nodiscard]] bool loadedWithServerResourcePacksDisabled() const noexcept {
        return mLoadedWithServerResourcePacksDisabled;
    }
    [[nodiscard]] bool schedulePendingReload(
        std::filesystem::path const& filePath,
        int                          restoreTick,
        std::string*                 error = nullptr
    ) override;
    void mergeCompatibilityStats(core::format::ReplayCompatibilityReport& report) const override;
    void enforceReplayWorldTime(std::optional<float> partialTickOverride = std::nullopt) override;
    void publishCompatSnapshot() const override;

    // Snapshot, packet, chunk & persistent dispatch
    [[nodiscard]] ports::SnapshotPrepareResult
                       prepareSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) override;
    void               beginSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) override;
    void               endSnapshot(int32_t chunkIndex) override;
    void               applyConfigurationPacket(uint16_t packetId, std::string_view payload) override;
    void               applyGamePacket(uint16_t packetId, std::string_view payload) override;
    void               applyLocalPlayerPayload(std::string_view payload) override;
    void               applyEntityMoves(std::span<core::format::EntityMoveSample const> moves) override;
    void               onLocalCameraOffset(ports::ReplayCameraOffsetEvent const& event) override;
    void               onLocalViewSamples(std::span<ports::ReplayLocalViewSample const> samples) override;
    void               onMemorySound(ports::ReplayMemorySoundEvent const& event) override;
    void               onModData(ports::ReplayModRecordEvent const& event) override;
    void               applyPersistentChunk(std::string_view payload) override;
    void               applyPersistentBlockUpdates(core::format::PersistentBlockUpdates const& batch) override;
    void               applyPersistentBlockUpdate(core::format::PersistentBlockUpdateEntry const& entry) override;
    void               applyPersistentItemUpdate(core::format::PersistentItemUpdateEntry const& entry) override;
    [[nodiscard]] bool shouldInterruptCurrentTick() const noexcept override;
    [[nodiscard]] bool shouldDispatchMemorySounds() const noexcept override;
    void               setBulkSeekMode(bool active) override;
    void               onTickAdvanced(int32_t currentTick, bool bulkSeek) override;

    // Seek, playback state, export & preview sync
    void onSeekRequested(int targetTick, bool exportSeek, bool forceSnapshot) override;
    void onSeekFinished(int landedTick, bool resumeAfterSeek) override;
    void onPausedChanged(bool paused) override;
    void onPlaybackSpeedChanged(float speed) override;
    void onExportTimeline(bool active) override;
    void onExportInitFinished() override;
    void onExportCompatCameraChanged(
        state::editing::model::CameraKeyframeMode mode,
        std::optional<std::string_view>           subject
    ) override;
    void               moveExportObserver(keyframe::CameraRenderState const& pose) override;
    void               syncPreviewAfterSeek() override;
    [[nodiscard]] bool isReplaySettled() const override;

    // Camera raycast, environment & entity visibility
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override;
    [[nodiscard]] state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) const override;
    void                   setTimeOfDayOverride(std::optional<double> ticks) override;
    void                   setWeatherOverride(core::replay::ReplayWeatherMode mode) override;
    void                   setSolidSky(bool enabled, uint32_t color) override;
    [[nodiscard]] uint64_t entityBindingRevision() const override;
    void                   applyEntityVisibility(
                          state::editing::model::SceneVisibility const& visibility,
                          uint64_t                                      subjectGeneration
                      ) override;
    void clearEntityVisibility() override;
    void invalidateEntityVisibility() noexcept override;

    // Client-tick loop & async injection
    [[nodiscard]] bool beginClientTick() override;
    void               endClientTick(bool freezeLevel) override;
    void               onWorldReady() override;
    [[nodiscard]] ports::InjectionDrainStatus
    drainPendingInjection(std::optional<std::chrono::steady_clock::time_point> deadline, bool isExportSeek) override;
    [[nodiscard]] bool chunkInjectionHoldsReplay() const noexcept override;
    void               holdItemUseBetweenTicks() override;
    void               beforePreviewTickAdvance(int nextTick) override;
    void               afterReplayTickAdvanced(bool bulkCatchUp) override;

    // Mutation gate, seek window & failure
    [[nodiscard]] ports::MutationGateStatus prepareMutationForSnapshot() override;
    [[nodiscard]] ports::MutationGateStatus prepareMutationForSeek(int targetTick, bool fastForward) override;
    [[nodiscard]] bool canRedirectSeekInPlace(int newTargetTick, bool duringChunkInjection) const override;
    void               onSeekRedirectedInPlace(int newTargetTick, bool duringChunkInjection) override;
    [[nodiscard]] bool onSeekWindowEntered(int currentTick, int targetTick, bool exportSeek) override;
    void beforeSeekCatchUpTick(int currentTick, int targetTick, bool exportSeek, bool bulkCatchUp) override;
    [[nodiscard]] bool flushSeekLandingChunks() override;
    void               onSessionFailure(std::string_view reason) override;

    // Native observer camera & live entity roster overrides
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleNativeEntityAnchor(core::replay::ReplaySampleTime const& time, std::string_view choice) const override;
    [[nodiscard]] std::optional<int64_t> resolveNativeSubjectRawId(std::string_view choice) const override;
    [[nodiscard]] std::vector<ports::ReplayPlayerInfo> nativeReplayPlayers() const override;
    [[nodiscard]] std::vector<ports::ReplayEntityInfo> nativeReplayEntities() const override;
    [[nodiscard]] ports::OrbitCameraSnapshot           nativeThirdPersonOrbitSnapshot() const override;
    [[nodiscard]] std::string                          nativeUserSubjectChoice() const override;
    void                                               setNativeSubjectChoice(std::string choice) override;
    void               setNativeShotSubject(std::optional<std::string> subject) override;
    [[nodiscard]] bool isNativeFollowingRecordedPlayer() const noexcept override {
        return mFollowRecordedPlayer.load(std::memory_order_acquire);
    }
    void               setNativeFollowRecordedPlayer(bool follow) override;
    [[nodiscard]] bool isNativeFollowThirdPerson() const noexcept override {
        return mFollowThirdPerson.load(std::memory_order_acquire);
    }
    void setNativeFollowThirdPerson(bool thirdPerson) override;
    void adjustNativeThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) override;
    void adjustNativeFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) override;
    void resetNativeThirdPersonOrbit() override;
    void requestNativeParkObserver(keyframe::CameraRenderState const& pose) override;
    void requestNativeTeleportToRecordedPlayer() override;
    [[nodiscard]] std::optional<keyframe::CameraRenderState> nativeCurrentCameraViewpoint() const noexcept override;

    // =========================================================================
    // playback::replay::IWindowsReplayHookBridge overrides
    // =========================================================================

    // Lifecycle / tick
    void               onLevelStartJoin() override;
    void               onLevelJoinCancelled() override;
    void               onLevelJoined(Player& player) override;
    void               onLevelExit() override;
    [[nodiscard]] bool matchesReplayLevel(Level const& level) const override { return isReplayLevel(level); }
    void               stop() override;
    void               tick() override;
    void               updateControlPlane() override;
    void               tryFinalizeWorldCleanup() override;
    [[nodiscard]] bool shouldSuppressServerSubTick(Level& level) noexcept override;
    [[nodiscard]] bool isIsolatingReplayWorld() const noexcept override {
        return mActive.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool isReplayWorldCleanupPending() const noexcept override {
        return mCleanupState.load(std::memory_order_acquire) != CleanupState::None;
    }

    // Network / chunks / packs
    [[nodiscard]] bool isInjectingPacket(Packet const* packet) const override {
        return packet && mInjectingPacket.load(std::memory_order_acquire) == packet;
    }
    [[nodiscard]] std::shared_ptr<ResourcePacksInfoPacket const> getReplayResourcePacksInfo() const override {
        return mReplayResourcePacksInfo.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::shared_ptr<ResourcePackStackPacket const> getReplayResourcePackStack() const override {
        return mReplayResourcePackStack.load(std::memory_order_acquire);
    }
    void                                                    applyRecordedBlockRegistry() override;
    [[nodiscard]] bool                                      hasRecordedItemRegistry() const override;
    [[nodiscard]] std::shared_ptr<ItemRegistryPacket const> takeRecordedItemRegistry() override;
    void               logRecordedItemRegistryApplied(ItemRegistryPacket const& packet) const override;
    void               onLevelChunkHandled(ChunkPos const& pos, Dimension const& dimension) override;
    void               configureReplayDimension(DimensionArguments& arguments) const override;
    [[nodiscard]] bool isReplayWorldLevelId(std::string_view levelId) const override;
    [[nodiscard]] bool shouldIsolateChunkPackets() const override;
    void               captureNetworkContext(LegacyClientNetworkHandler& handler) override;
    [[nodiscard]] bool shouldSuppressNativeChunk(ChunkPos const& pos, DimensionType packetDimension) const override;

    // Render / camera / screen / pick
    void               allowServerSubTicks(int count = 2) noexcept override;
    [[nodiscard]] bool hasPendingObserverServerSync() const noexcept override {
        return mObserverServerSyncCompletedSequence.load(std::memory_order_acquire)
             < mObserverServerSyncSequence.load(std::memory_order_acquire);
    }
    [[nodiscard]] IClientInstance*   getExportClientInstance() const noexcept override;
    [[nodiscard]] std::optional<int> getObserverDimensionId() const noexcept override;

    [[nodiscard]] Player*  getReplayPlayer() const noexcept override { return mReplayPlayer; }
    [[nodiscard]] uint64_t seekFinishCount() const noexcept override {
        return mSeekFinishCount.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool isFollowViewActive() const noexcept override {
        if (mFollowRecordedPlayer.load(std::memory_order_acquire)) return true;
        return mPreviewShotMode.load(std::memory_order_acquire) == PreviewShotMode::Person;
    }
    [[nodiscard]] std::unique_ptr<visuals::ScopedReplayEntityPose>
    createReplayEntityRenderScope(core::replay::ReplaySampleTime const& sample) override;
    [[nodiscard]] std::optional<keyframe::CameraRenderState> pinFollowObserverForRender(
        std::optional<core::replay::ReplaySampleTime> sampleTimeOverride = std::nullopt
    ) override;
    void               syncFollowedPlayerHud() override;
    [[nodiscard]] bool isWaitingForScreenClose() const noexcept override {
        return mWaitingForScreenClose.load(std::memory_order_acquire);
    }
    void setMinecraftScreenModel(std::shared_ptr<MinecraftScreenModel> const& screenModel) override;
    void updateObserverPreview() override;
    [[nodiscard]] std::optional<std::array<int, 3>> pickBlock(
        state::editing::model::Vec3 const& origin,
        state::editing::model::Vec3 const& direction,
        float                              maxDistance
    ) const override;
    [[nodiscard]] uint64_t requestBlockPick(
        state::editing::model::Vec3 const& origin,
        state::editing::model::Vec3 const& direction,
        float                              maxDistance
    ) override;
    [[nodiscard]] ports::BlockPickResult pollBlockPickPort(uint64_t token) const override {
        if (token == 0) {
            return {
                ports::BlockPickState::Idle,
                {0, 0, 0}
            };
        }
        auto const res = pollBlockPick(token);
        if (!res.ready) {
            return {
                ports::BlockPickState::Pending,
                {0, 0, 0}
            };
        }
        if (res.block) return {ports::BlockPickState::Hit, *res.block};
        return {
            ports::BlockPickState::Miss,
            {0, 0, 0}
        };
    }

private:
    class DimensionRuntimeAdapter final : public ports::IDimensionRuntime {
    public:
        explicit DimensionRuntimeAdapter(WindowsReplayBackend& owner);
        void requestDimensionTeleport(ports::DimensionTeleportRequest request, Completion completion) override;
        [[nodiscard]] ports::DimensionTransitionSnapshot readDimensionTransitionSnapshot() const noexcept override;
        [[nodiscard]] bool                               sendDimensionChangeAck() override;

    private:
        WindowsReplayBackend& mOwner;
    };

    // =========================================================================
    // Constants & internal data types
    // =========================================================================

    // Interactive seeks wait on their batch, so they inject every column without this limit.
    static constexpr size_t MAX_LEVEL_CHUNKS_IN_FLIGHT          = 64;
    static constexpr size_t MAX_SUB_CHUNK_ENTRIES_PER_PACKET    = 1536;
    static constexpr size_t SNAPSHOT_GAME_PACKETS_PER_TICK      = 16;
    static constexpr int    CHUNK_INJECTION_STALL_TIMEOUT_TICKS = 20 * 30;
    static constexpr int    REPLAY_WORLD_DELETE_TIMEOUT_TICKS   = 20 * 30;
    static constexpr size_t MaxSkippedCustomPacketWarnings      = 8;

    enum class CleanupState : uint8_t { None, WaitingForExit, ReadyToDelete, DeleteIssued };
    enum class SnapshotGamePacketPhase : uint8_t { StreamingChunks, WaitingAfterPlayerList, WaitingAfterEntities };
    enum class SubChunkApplyResult : uint8_t { Applied, TargetBusy, Failed };

    using SnapshotColumnIdentity = core::replay::SnapshotColumnIdentity;

    struct PendingSubChunkPacket {
        int                   index = -1;
        std::string           payload;
        std::vector<ChunkPos> targets;
        std::vector<ChunkPos> dependencies;
        bool                  injected{};
    };

    struct SubChunkEntryMeta {
        ChunkPos column;
        int      subChunk{};
        bool     successful{};
    };

    struct ChunkPacketMeta {
        bool                           initialized{};
        bool                           isLevelChunk{};
        bool                           cacheEnabled{};
        bool                           clientNeedsToRequestSubchunks{};
        DimensionType                  dimensionId{};
        ChunkPos                       pos;
        size_t                         totalSubChunkEntries{};
        std::vector<SubChunkEntryMeta> subChunkEntries;
    };

    struct FollowedChunkCenter {
        std::string subject;
        float       x{};
        float       z{};
    };

    struct ReplayDimensionProfile {
        struct RecordedCustomDimension {
            int32_t                                       dimensionId{};
            std::string                                   name;
            int32_t                                       minHeight{};
            int32_t                                       maxHeight{};
            DimensionDefinitionGroup::DimensionDefinition definition{};
        };

        std::string                                                         levelId;
        std::unordered_map<int, core::replay::RecordedDimensionHeightRange> heightRanges;
        std::unordered_map<int, std::string>                                names;
        std::unordered_map<int, RecordedCustomDimension>                    customDimensions;
    };

    struct PendingReloadState {
        std::filesystem::path          replayPath;
        std::optional<SteadyTimePoint> readySince;
        std::optional<SteadyTimePoint> lastPopAt;
    };

    struct ThirdPersonOrbitState {
        bool                        initialized{false};
        float                       yaw{0.0f};      // unwrapped world yaw in degrees
        float                       pitch{15.0f};   // clamped [-89.0f, 89.0f]
        float                       distance{4.0f}; // clamped [1.0f, 32.0f]
        state::editing::model::Vec3 offset{0.0f, 0.0f, 0.0f};
    };

    struct ReplayPlayerRecord {
        ActorUniqueID id;
        std::string   name;
        bool          recorder{};
        // False means the identity is known but no player actor is in the current dimension.
        bool present{};
    };

    // Item-use duration each recorded player had after the last replay tick; the client ticks it between ticks too.
    struct HeldItemUse {
        void const* item{};
        int         duration{};
    };

    struct EntityAnchorMeta {
        std::optional<visuals::EntityRenderKey> renderKey;
        bool                                    isRecorder{};
        bool                                    isPlayer{};
        float                                   eyeHeight{};
        float                                   postureOffsetY{};
        float                                   fallbackX{};
        float                                   fallbackY{};
        float                                   fallbackZ{};
        float                                   fallbackYaw{};
        float                                   fallbackPitch{};
    };

    struct PendingBlockPickRequest {
        uint64_t                    token{};
        state::editing::model::Vec3 origin;
        state::editing::model::Vec3 direction;
        float                       maxDistance{};
    };

    struct CompletedBlockPick {
        uint64_t                          token{};
        std::optional<std::array<int, 3>> block;
    };

    struct BlockPickResult {
        bool                              ready{false};
        std::optional<std::array<int, 3>> block;
    };

    struct CompatSnapshotGuard {
        WindowsReplayBackend const& backend;
        ~CompatSnapshotGuard() {
            if (backend.isActive()) backend.publishCompatSnapshot();
        }
    };

    // =========================================================================
    // Private helper declarations grouped by TU
    // =========================================================================

    // --- Core (WindowsReplayBackendCore.cpp) ---
    void               failAction(std::string message);
    [[nodiscard]] bool hasActionError() const noexcept { return mActionError.has_value(); }
    void               clearActionError() noexcept { mActionError.reset(); }
    void               clearReplayData();
    void               bumpEntityBindingRevision() noexcept;
    void               finishWorldCleanup();
    void               clearPendingReloadState() noexcept;
    [[nodiscard]] bool isActive() const noexcept { return mActive.load(std::memory_order_acquire); }
    [[nodiscard]] bool isCrossVersionMode() const noexcept {
        return mCompatibilityMode == core::format::ReplayCompatibilityMode::Upgrade
            || mCompatibilityMode == core::format::ReplayCompatibilityMode::Downgrade;
    }
    void                  recordDroppedFrames(uint32_t count = 1);
    void                  recordDroppedPacket(uint32_t count = 1);
    void                  recordDroppedBlocks(uint32_t count = 1);
    void                  recordDroppedEntities(uint32_t count = 1);
    void                  recordDroppedItems(uint32_t count = 1);
    [[nodiscard]] bool    isInSeekBulkCatchUp() const noexcept;
    void                  restoreAfterSeekBulkCatchUp(bool syncRosterAndObserver);
    void                  settleAfterSeek();
    void                  syncLevelSimPause(bool freeze);
    [[nodiscard]] bool    sendRecordedTickPacket();
    [[nodiscard]] double  getCompatReplayTimeSeconds() const noexcept;
    [[nodiscard]] int64_t getRecordedPlayerRuntimeId() const noexcept;
    [[nodiscard]] int64_t getFollowedActorRuntimeId() const noexcept;
    [[nodiscard]] int64_t resolveFollowedActorRuntimeId(std::optional<std::string> const& subjectChoice) const noexcept;
    [[nodiscard]] integration::CompatCameraResolveResult resolveEffectiveCompatCamera() const;

    // --- World (WindowsReplayBackendWorld.cpp) ---
    // Built in WindowsReplayBackendWorld.cpp so Level.h stays out of this header.
    [[nodiscard]] static std::unique_ptr<ports::IWorldEnvironment> makeWorldEnvironment(WindowsReplayBackend& backend);
    void                                                           primePausedWeatherRenderer();
    [[nodiscard]] bool                                             ensureReplayDimension(
                                                    DimensionType                                target,
                                                    core::format::PlaybackSnapshotContext const& ctx,
                                                    bool                                         relocateWithinDimension = false
                                                );
    void               processPendingDimensionTransition();
    void               completeReplayDimensionTransition();
    void               resetDimensionScopedReplayState();
    [[nodiscard]] bool refreshReplayPlayer();
    [[nodiscard]] bool clearRecordedEntities();
    [[nodiscard]] bool clearReplayObjectives();
    void               clearNetworkContext();
    [[nodiscard]] bool tryStartPendingReload(ClientInstance& client);
    static void        extractRecordedCustomDimensions(
               std::vector<core::format::SerializedPacket> const&       packets,
               ReplayDimensionProfile&                                  profile,
               std::vector<core::replay::RecordedDimensionDataPayload>& outPayloads
           );
    void        applyRecordedDimensionDataToClient();
    static void registerCustomDimension(
        Level&                                                 level,
        ReplayDimensionProfile::RecordedCustomDimension const& custom,
        std::string_view                                       side
    );
    [[nodiscard]] std::optional<DimensionType> pendingReplayDimension() const noexcept {
        auto const id = mDimensionTransition.pendingDimensionId();
        if (!id) return std::nullopt;
        return game::compat::makeDimensionType(*id);
    }

    // --- Packs (WindowsReplayBackendPacks.cpp) ---
    [[nodiscard]] bool prepareReplayResourcePacks(std::vector<core::format::SerializedPacket> const& packets);
    void               releaseReplayResourcePacks();
    void               prepareRecordedBlockRegistry(std::vector<core::format::SerializedPacket> const& packets);
    void               prepareRecordedItemRegistry(std::vector<core::format::SerializedPacket> const& packets);
    size_t             preloadRecordedBlockGeometry(std::vector<RecordedBlockProperty> const& properties);
    size_t             injectRecordedBlockMaterialComponents(std::vector<RecordedBlockProperty> const& properties);

    // --- Chunks (WindowsReplayBackendChunks.cpp) ---
    // Live actor of the camera's current non-recorder subject, only when that actor is in this snapshot's dimension.
    [[nodiscard]] std::optional<FollowedChunkCenter> followedPlayerChunkCenter(DimensionType const& snapshotDimension);
    [[nodiscard]] std::string const*                 resolveChunkPacket(int index, bool levelChunk) const noexcept;
    [[nodiscard]] ChunkPacketMeta const*             getOrDecodeChunkPacketMeta(int index, bool levelChunk);
    [[nodiscard]] static core::replay::ReplaySeekDeferralState::RecordedChunk
                       recordedSeekChunk(ChunkPacketMeta const& meta, bool levelChunk);
    [[nodiscard]] bool prepareChunkInjectionPlan(core::format::PlaybackSnapshotContext const& ctx);
    [[nodiscard]] bool ensureChunkInjectionPlan();
    [[nodiscard]] bool
    tryFinishChunkInjection(std::optional<std::chrono::steady_clock::time_point> catchUpDeadline = std::nullopt);
    [[nodiscard]] bool                  finishChunkInjection();
    void                                completeSnapshotChunkInjection();
    [[nodiscard]] std::optional<size_t> levelChunksInFlightLimit() const;
    [[nodiscard]] bool                  injectPendingLevelChunks(std::chrono::steady_clock::time_point deadline);
    [[nodiscard]] bool
    injectReadySubChunkPackets(size_t& injectedPackets, std::chrono::steady_clock::time_point deadline);
    [[nodiscard]] SubChunkApplyResult
                       injectReadySubChunkPacket(PendingSubChunkPacket& pending, size_t& injectedPackets);
    void               prepareSubChunkReadiness();
    void               clearSubChunkReadiness();
    void               updateCenterChunkReadiness();
    [[nodiscard]] bool injectChunkPacket(std::string_view payload, MinecraftPacketIds packetId);
    [[nodiscard]] bool applyRequestModeLevelChunkDirect(std::string_view payload);
    [[nodiscard]] bool applyRequestModeLevelChunkData(LevelChunkPacket const& packet);
    [[nodiscard]] SubChunkApplyResult applySubChunkDirect(std::string_view payload);
    void                              compactPendingChunkInjectionQueue();
    void                              enqueueCachedChunkPacket(int index, bool levelChunk);
    [[nodiscard]] int                 cacheInlineChunkPacket(MinecraftPacketIds packetId, std::string payload);
    void                              invalidateSnapshotColumns(Packet const& packet);
    [[nodiscard]] bool                seekChunkDeferralOpen() const;
    [[nodiscard]] bool                deferSeekChunk(int index, bool levelChunk);
    [[nodiscard]] bool                holdSeekBlockPacket(Packet const& packet, std::string_view payload);
    [[nodiscard]] bool                canStreamTimelineChunks() const;
    void                              trackStreamingChunk(int index, bool levelChunk);
    [[nodiscard]] bool                injectStreamingLevelChunk(ChunkPos const& column);
    void                              flushSeekChunks();
    [[nodiscard]] bool                releaseSeekPackets();
    void                              clearSeekChunkDeferral();

    // --- Packets (WindowsReplayBackendPackets.cpp) ---
    [[nodiscard]] bool
    applyGamePacketInternal(MinecraftPacketIds packetId, std::string_view payload, bool recordedLocalPlayer = false);
    void               warnSkippedCustomPacket(std::string_view reason);
    [[nodiscard]] bool applyPendingSnapshotLocalPlayer();
    [[nodiscard]] bool flushPendingSnapshotGamePackets(
        bool                                         playerListOnly,
        size_t                                       maxPackets,
        std::chrono::steady_clock::time_point const& deadline
    );

    // --- Actions (WindowsReplayBackendActions.cpp) ---
    [[nodiscard]] bool dispatchEntityMovementPacket(std::shared_ptr<Packet>& packet);
    void               decayIdleAnimationsForTick(int tick);

    // --- Observer (WindowsReplayBackendObserver.cpp) ---
    [[nodiscard]] bool isFollowViewThirdPerson() const noexcept {
        if (mFollowRecordedPlayer.load(std::memory_order_acquire)) {
            return mFollowThirdPerson.load(std::memory_order_acquire);
        }
        return mPreviewShotMode.load(std::memory_order_acquire) == PreviewShotMode::Person
            && mShotThirdPerson.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool isPreviewing() const noexcept {
        return mPreviewShotMode.load(std::memory_order_acquire) != PreviewShotMode::None;
    }
    [[nodiscard]] bool isFirstPersonFollowView() const noexcept {
        return isFollowViewActive() && !isFollowViewThirdPerson();
    }
    [[nodiscard]] bool isThirdPersonFollowView() const noexcept {
        return isFollowViewActive() && isFollowViewThirdPerson();
    }
    void parkReplayCameraAtPreview();
    void parkObserverAtPose(keyframe::CameraRenderState const& pose);
    void parkObserverAfterFollow();
    void releasePreviewObserver();
    void updatePausedObserverPreview();
    void moveObserverTo(::Vec3 const& feetPosition, ::Vec2 const& rotation);
    void teleportReplayPlayer(::Vec3 const& feetPosition, ::Vec2 const& rotation);
    void syncPreviewObserverForTick(int targetTick, bool onlyIfMoved = false);
    void syncSeekObserver();
    // Parks the observer on the recorded player for a pending teleport or while following; true if following.
    [[nodiscard]] bool updateSubjectFollow();
    // Where the observer must sit to see through the recorded player's eyes right now.
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleSubjectFollowState(std::optional<core::replay::ReplaySampleTime> sampleTimeOverride = std::nullopt) const;
    // Align the server authority with the client so a paused replay isn't pulled back.
    void syncObserverServerPosition(::Vec3 const& feetPosition, ::Vec2 const& rotation);
    void invalidateObserverServerSync() noexcept;
    void rememberReplayPlayer(std::string uuid, std::string name, ActorUniqueID id, bool recorder);
    void noteReplayIdentity(std::string uuid, std::string name, ActorUniqueID id, bool recorder);
    void forgetReplayIdentity(std::string const& uuid);
    void markReplayPlayerAbsent(ActorUniqueID id);
    void clearReplayPlayers(bool clearChoice);
    // Updates who is spawned. Identities from the player list stay until a player-list remove.
    void refreshReplayPlayerRoster();
    void restoreObserverSkin();
    void applyObserverSkin(::SerializedSkinRef const& skin);
    void restoreFollowedPlayerHud();
    void rebindReplaySubject();
    void refreshReplaySubjectBinding();
    // Points the follow view at the preview camera track under the playhead. Export drives its own shots.
    void updatePreviewShot();
    void clearPreviewShot();
    // Applies the hide and perspective state of the effective follow view when it changes.
    void                                       applyFollowView();
    [[nodiscard]] std::string                  replaySubjectChoice() const;
    [[nodiscard]] std::string                  replaySubjectLabel(std::string const& choice) const;
    [[nodiscard]] std::optional<ActorUniqueID> resolveReplaySubjectId(std::string_view choice) const;
    // Game-thread snapshot of the actors the editor can pick, read by the UI under its own mutex.
    void refreshReplayEntityList();
    // Reads the followed actor's flags once per replay tick. snap drops the smoothed eye offset immediately.
    void                          updateReplaySubjectPosture(bool snap);
    [[nodiscard]] bool            isOnClientThread() const;
    void                          processPendingBlockPick();
    void                          clearBlockPickState();
    [[nodiscard]] BlockPickResult pollBlockPick(uint64_t token) const;

    // --- ScreenPreview (WindowsReplayBackendScreenPreview.cpp) ---
    // Tracks the recorded screen state; true when the packet was consumed (open/close), false to apply it normally.
    [[nodiscard]] bool trackScreenPacket(MinecraftPacketIds packetId, std::string_view payload);
    bool               dispatchUiPacket(std::shared_ptr<Packet> packet);
    void               openScreenPreview(core::replay::RecordedScreen const& screen);
    void               closeScreenPreview(char const* reason);
    void               updateScreenPreview();
    [[nodiscard]] bool hasPoppableReplayScreenOpen() const;
    // Closes any open preview/native screen and waits for SceneStack to pop it before entity-removing mutations.
    [[nodiscard]] bool                                ensureReplayScreenClosedForMutation(char const* reason);
    [[nodiscard]] core::replay::RecordedScreen const* recordedScreenOpenAt(int tick) const;
    // Brings the preview in line with the recorded screen after a seek landed.
    void syncScreenPreviewAfterSeek();

    // =========================================================================
    // Instance state (Windows MC-SDK + mirrored engine state; zero singletons)
    // =========================================================================

    // Non-owning session/engine bindings set by Windows platform factory.
    ports::IReplaySession*      mSession{nullptr};
    core::replay::ReplayEngine* mEngine{nullptr};

    // Core tick, seek & lifecycle state
    int                        mCurrentTick{0};
    int                        mActiveChunkIndex{0};
    uint64_t                   mSessionTickSerial{0};
    uint64_t                   mChunkInjectionCountedSerial{0};
    std::atomic<bool>          mActive{false};
    bool                       mIsPaused{false};
    float                      mPlaybackSpeed{1.0f};
    bool                       mExportTimelineActive{false};
    bool                       mBulkSeekActive{false};
    int                        mSeekTargetTick{-1};
    bool                       mSeekIsExport{false};
    bool                       mSeekBulkCatchUpDirty{false};
    bool                       mSnapMovementDuringSeek{false};
    bool                       mSeekParticlesCleared{false};
    bool                       mSeekParticlesStale{false};
    bool                       mIsProcessingSnapshot{false};
    std::optional<std::string> mActionError;

    // Archive metadata & compatibility counters populated from onArchiveOpened()
    std::filesystem::path                   mReplayFilePath;
    core::format::PlaybackMeta              mMeta{};
    mutable std::mutex                      mCompatibilityMutex;
    core::format::ReplayCompatibilityMode   mCompatibilityMode{core::format::ReplayCompatibilityMode::SameProtocol};
    core::format::ReplayCompatibilityReport mCompatibilityReport{};
    uint32_t                                mDroppedFrames{0};
    uint32_t                                mDroppedPackets{0};
    uint32_t                                mDroppedBlocks{0};
    uint32_t                                mDroppedEntities{0};
    uint32_t                                mDroppedItems{0};
    std::vector<core::format::PlaybackSnapshotContext>   mSnapshotContexts;
    std::vector<core::format::SerializedPacket>          mInitialConfigPackets;
    std::optional<core::format::PlaybackSnapshotContext> mActiveSnapshotContext;

    // World, level, dimension, cleanup, reload & environment state
    std::atomic<bool>                                          mReplayWorldJoined{false};
    bool                                                       mWorldReady{false};
    bool                                                       mReplayFailed{false};
    std::atomic<int>                                           mAllowedServerSubTicks{0};
    std::atomic<Dimension const*>                              mReplayDimension{nullptr};
    bool                                                       mInitialSnapshotApplied{false};
    bool                                                       mLevelSimFrozen{false};
    std::weak_ptr<MinecraftScreenModel>                        mScreenModel;
    Player*                                                    mReplayPlayer{nullptr};
    LegacyClientNetworkHandler*                                mNetworkHandler{nullptr};
    std::string                                                mReplayLevelId;
    std::atomic<std::shared_ptr<ReplayDimensionProfile const>> mReplayDimensionProfile;
    DimensionRuntimeAdapter                                    mDimensionRuntime{*this};
    core::replay::ReplayDimensionCoordinator                   mDimensionCoordinator{mDimensionRuntime};
    core::replay::ReplayDimensionTransitionTracker&            mDimensionTransition{mDimensionCoordinator.tracker()};
    std::atomic<CleanupState>                                  mCleanupState{CleanupState::None};
    int                                                        mCleanupWaitTicks{0};
    bool                                                       mOrphanReplayWorldsScanned{false};
    std::optional<PendingReloadState>                          mPendingReload;
    std::optional<int>                                         mPendingRestoreTickAfterReload;
    // Declared out of line in WindowsReplayWorldEnv.h so Level.h stays out of this header.
    // The applier holds a reference, so the sink must be constructed first and must outlive it.
    std::unique_ptr<ports::IWorldEnvironment> mWorldEnvironment;
    core::replay::WorldEnvironmentApplier     mEnvironment;
    bool                                      mWeatherRendererNeedsPrime{false};
    std::optional<::Vec3>                     mLastPrimedWeatherPos;
    // Client main thread owning the live Level, Player, and BlockSource for raycasts.
    std::atomic<std::thread::id> mClientThreadId{};

    // Resource packs, StartGame, block registry, item registry & custom dimension data
    std::atomic<std::shared_ptr<ResourcePacksInfoPacket const>> mReplayResourcePacksInfo;
    std::atomic<std::shared_ptr<ResourcePackStackPacket const>> mReplayResourcePackStack;
    bool                                                        mReplayCachedResourcePacksLoaded{false};
    std::optional<std::filesystem::path>                        mMountedReplayPacks;
    bool                                                        mReplayHasServerResourcePacks{false};
    bool                                                        mLoadedWithServerResourcePacksDisabled{false};
    std::atomic<ports::ServerResourcePackStatus> mServerResourcePackStatus{ports::ServerResourcePackStatus::None};
    bool                                         mUsingPersistentChunks{false};
    std::shared_ptr<StartGamePacket const>       mReplayStartGame;
    std::vector<core::replay::RecordedDimensionDataPayload> mReplayDimensionDataPayloads;
    // applyRecordedBlockRegistry runs from two hooks that can fire concurrently while the replay world loads.
    std::recursive_mutex mRecordedBlockRegistryMutex;
    bool                 mRecordedBlockRegistryApplied{false};
    // Decoded when the local world's item packet arrives. Reading it at replay start asserts: the packet locks
    // the thread item registry, which is empty on the main menu.
    mutable std::mutex mReplayItemRegistryMutex;
    std::string        mReplayItemRegistryPayload;
    std::atomic_bool   mRecordedItemRegistryApplied{false};

    // Chunk injection, inline chunk pool & seek deferral state
    int                                          mChunkInjectionTicks{0};
    int                                          mChunkInjectionIdleTicks{0};
    size_t                                       mPendingLevelChunkCursor{0};
    size_t                                       mPendingSubChunkCursor{0};
    size_t                                       mInjectedLevelChunks{0};
    size_t                                       mInjectedSubChunkPackets{0};
    size_t                                       mInjectedSubChunkEntries{0};
    size_t                                       mReusedSnapshotColumns{0};
    size_t                                       mDirectLevelChunks{0};
    size_t                                       mDirectSubChunkPackets{0};
    size_t                                       mDirectSubChunkEntries{0};
    size_t                                       mBusySubChunkPackets{0};
    std::atomic<bool>                            mChunkCompletionObserved{false};
    bool                                         mChunkInjectionPending{false};
    bool                                         mApplyingChunkSnapshot{false};
    bool                                         mChunkInjectionPlanPrepared{false};
    bool                                         mCenterChunksReady{false};
    SnapshotGamePacketPhase                      mSnapshotGamePacketPhase{SnapshotGamePacketPhase::StreamingChunks};
    core::replay::ReplaySeekDeferralState        mSeekDeferral;
    std::chrono::steady_clock::time_point        mChunkInjectionStartedAt{};
    std::vector<double>                          mChunkInjectionDurationsMs;
    double                                       mChunkPlanPreparationMs{0.0};
    std::vector<std::string>                     mChunkPackets;
    std::vector<std::string>                     mSubChunkPackets;
    std::vector<ChunkPacketMeta>                 mChunkPacketMetaCache;
    std::vector<ChunkPacketMeta>                 mSubChunkPacketMetaCache;
    std::unordered_map<size_t, std::vector<int>> mInlineLevelChunkPacketIndices;
    std::unordered_map<size_t, std::vector<int>> mInlineSubChunkPacketIndices;
    std::mutex                                   mPendingLevelChunksMutex;
    std::unordered_multiset<ChunkPos>            mPendingLevelChunks;
    std::unordered_set<ChunkPos>                 mCompletedLevelChunkPositions;
    // Guarded by mPendingLevelChunksMutex; positions newly added to mCompletedLevelChunkPositions, not yet applied to
    // the SubChunk readiness below.
    std::vector<ChunkPos>                                mNewlyCompletedLevelChunkPositions;
    std::vector<int>                                     mPendingLevelChunkIndices;
    std::unordered_set<ChunkPos>                         mSnapshotChunks;
    std::unordered_set<ChunkPos>                         mApplyingSnapshotChunks;
    std::optional<DimensionType>                         mChunkIsolationDimension;
    std::unordered_map<ChunkPos, SnapshotColumnIdentity> mAppliedSnapshotColumns;
    std::unordered_map<ChunkPos, SnapshotColumnIdentity> mPendingSnapshotColumns;
    std::unordered_set<ChunkPos>                         mDirtySnapshotColumns;
    std::unordered_set<ChunkPos>                         mReusableSnapshotColumns;
    std::unordered_set<ChunkPos>                         mDirectSnapshotColumns;
    std::unordered_set<ChunkPos>                         mDirectSubChunkColumns;
    std::unordered_set<int>                              mDirectLevelChunkIndices;
    std::vector<int>                                     mPendingSubChunkIndices;
    std::vector<PendingSubChunkPacket>                   mPendingSubChunkPackets;
    // Indices into mPendingSubChunkPackets: those with every dependency completed, and those still waiting per column.
    std::priority_queue<size_t, std::vector<size_t>, std::greater<>> mReadySubChunkPackets;
    std::unordered_map<ChunkPos, std::vector<size_t>>                mSubChunkPacketsAwaitingColumn;
    std::vector<size_t>                                              mUnmetSubChunkDependencies;
    std::unordered_set<ChunkPos>                                     mCenterChunkPositions;
    // Last replay-chunk-center log signature, so identical plans do not log again.
    std::string                                               mChunkCenterLogKey;
    std::unordered_map<ChunkPos, size_t>                      mRemainingSubChunkPacketsByColumn;
    std::unordered_map<ChunkPos, std::shared_ptr<LevelChunk>> mRetainedReplayChunks;

    // Packet injection, recorded entities, animations, scoreboard & visibility
    size_t                                                      mSkippedCustomPacketWarnings{0};
    std::atomic<Packet const*>                                  mInjectingPacket{nullptr};
    std::optional<std::string>                                  mPendingSnapshotLocalPlayer;
    std::vector<std::pair<MinecraftPacketIds, std::string>>     mPendingSnapshotGamePackets;
    bool                                                        mFlushingSnapshotGamePackets{false};
    uint8_t                                                     mMemorySoundSlot{0};
    std::unordered_set<ActorUniqueID>                           mRecordedEntityIds;
    std::unordered_set<ActorUniqueID>                           mRecordedPlayerIds;
    std::optional<ActorUniqueID>                                mRecordedLocalPlayerId;
    std::unordered_map<ActorUniqueID, visuals::EntityRenderKey> mEntityRenderKeys;
    std::unordered_map<ActorUniqueID, HeldItemUse>              mHeldItemUse;
    core::replay::ReplayScoreboardTracker                       mReplayScoreboard;
    // Tick of the last real step written into each player's PlayerBobComponent. A tick with no movement decays it.
    std::unordered_map<int64_t, int>                      mReplayHandBobTick;
    std::unordered_map<int64_t, ReplayWalkAnimationState> mReplayWalkAnimations;
    std::unique_ptr<ReplayHotbarStore>                    mReplayHotbars;
    core::replay::EntityVisibilityDiff                    mEntityVisibilityDiff;
    std::atomic<uint64_t>                                 mEntityBindingRevision{1};

    // Observer camera, follow/orbit, HUD mirror, roster & block pick state
    bool                                       mObserverPreviewInRange{false};
    std::optional<keyframe::CameraRenderState> mPausedPreviewPose;
    uint64_t                                   mPausedPreviewSeekCount{0};
    std::atomic<bool>                          mFollowRecordedPlayer{false};
    std::atomic<bool>                          mFollowThirdPerson{false};
    // The camera track the preview is on: a keyframe track suspends the user's follow, a person track follows its
    // subject in its place.
    std::atomic<PreviewShotMode>               mPreviewShotMode{PreviewShotMode::None};
    std::atomic<bool>                          mShotThirdPerson{false};
    bool                                       mFollowViewApplied{false};
    bool                                       mFollowViewThirdApplied{false};
    bool                                       mTeleportToSubjectPending{false};
    std::optional<keyframe::CameraRenderState> mPendingObserverPark;
    std::optional<keyframe::CameraRenderState> mFollowHeldPose;
    bool                                       mFollowExitParkPending{false};
    // Guards the export compat shot together with the preview custom-third-person fields below.
    mutable std::mutex                                mCompatShotMutex;
    std::optional<integration::CompatTrackCameraShot> mExportCompatShot;
    bool                                              mPreviewCustomThirdPerson{false};
    std::string                                       mPreviewCustomThirdPersonSubject;
    mutable std::mutex                                mThirdPersonOrbitMutex;
    ThirdPersonOrbitState                             mThirdPersonOrbit;
    std::atomic<uint64_t>                             mSeekFinishCount{0};
    uint64_t                                          mObserverPreviewGeneration{0};
    ::Vec3                                            mLastObserverPreviewFeet{};
    ::Vec2                                            mLastObserverPreviewRotation{};
    std::optional<ChunkPos>                           mLastObserverServerSyncChunk;
    bool                                              mObserverServerPositionDirty{false};
    std::atomic<uint64_t>                             mObserverServerSyncEpoch{0};
    std::atomic<uint64_t>                             mObserverServerSyncSequence{0};
    std::atomic<uint64_t>                             mObserverServerSyncCompletedSequence{0};
    // Copied before the first observer skin swap and restored when the follow binding drops.
    std::unique_ptr<::SerializedSkinRef>                mObserverOriginalSkin;
    bool                                                mObserverSkinApplied{false};
    mutable std::mutex                                  mReplayPlayersMutex;
    std::unordered_map<std::string, ReplayPlayerRecord> mReplayPlayers;
    std::string                                         mReplaySubjectChoice;
    // The subject a person camera track names; overrides the user's choice while set.
    std::optional<std::string> mShotSubject;
    // Choice that already logged "not in this snapshot", so a missing player does not spam every tick.
    std::string mReplaySubjectGapChoice;
    // Played ticks an entity choice has had no actor. A removed entity hands the view back to the
    // recorder after a short grace; a re-add with the same id inside it binds again.
    int mReplaySubjectEntityMissingTicks{0};
    int mReplaySubjectEntityMissingLastTick{-1};
    // Observer hotbar saved while another player's HUD is shown, so the recorder's slots can be put back.
    std::unique_ptr<FollowedHudMirror>            mFollowedHudMirror;
    mutable std::mutex                            mEntityAnchorMutex;
    std::unordered_map<int64_t, EntityAnchorMeta> mEntityAnchors;
    std::optional<int64_t>                        mRecorderAnchorId;
    mutable std::mutex                            mReplayEntitiesMutex;
    std::vector<ports::ReplayEntityInfo>          mReplayEntities;
    mutable std::mutex                            mBlockPickMutex;
    uint64_t                                      mNextBlockPickToken{1};
    std::optional<PendingBlockPickRequest>        mPendingBlockPick;
    std::optional<CompletedBlockPick>             mCompletedBlockPick;

    // Recorded container / form screen preview state
    core::replay::ReplayScreenPreviewState mScreenPreviewState;
    std::atomic<bool>                      mWaitingForScreenClose{false};
};

} // namespace playback::platform::windows::replay
