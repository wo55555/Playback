#pragma once

#include "playback/core/format/AsyncArchiveWriter.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/ConfigurationPacketStore.h"
#include "playback/core/recording/DeferredSensitivePacketQueue.h"
#include "playback/core/recording/EntityMovementTracker.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/integration/CompatClock.h"
#include "playback/io/ReplayResourcePacks.h"
#include "playback/packet/PlaybackSetEquipmentPacket.h"
#include "playback/ports/IRecordingBackend.h"
#include "playback/ports/IRecordingSession.h"
#include "playback/visuals/ReplayThumbnail.h"

#include "playback/game/compat/DimensionCompat.h"

#include "mc/legacy/ActorRuntimeID.h"
#include "mc/legacy/ActorUniqueID.h"
#include "mc/platform/UUID.h"
#include "mc/world/level/ChunkPos.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class Block;
class LocalPlayer;
class Player;
class Level;
class LevelChunk;
class LevelChunkPacket;
class SubChunkPacket;
class Packet;
class Dimension;
class SaveContext;

namespace ll::thread {
class ThreadPoolExecutor;
}

namespace playback::packet {
struct PacketLifecycleSemantics;
}

namespace playback::record {

// IDs every recording stores the local player under.
inline constexpr uint64_t RecordedPlayerRuntimeIdValue = core::protocol::kRecordedPlayerRuntimeId;
inline constexpr int64_t  RecordedPlayerUniqueIdValue  = core::protocol::kRecordedPlayerUniqueId;

using playback::core::format::AsyncArchiveWriter;
using playback::core::format::PlaybackChunkWriter;
struct PlaybackSerializedGamePacket {
    int32_t     mPacketId;
    std::string mPayload;
};
using playback::core::format::PlaybackSnapshotContext;
using playback::packet::PacketLifecycleSemantics;
using playback::packet::PlaybackSetEquipmentPacket;

struct PlaybackView {
    float x     = 0.0f;
    float y     = 0.0f;
    float z     = 0.0f;
    float yaw   = 0.0f;
    float pitch = 0.0f;
};

// Camera position minus entity position, and the rendered FOV in degrees.
struct PlaybackCameraSample {
    float x   = 0.0f;
    float y   = 0.0f;
    float z   = 0.0f;
    float fov = 0.0f;
    // Absolute game camera pose, only captured while the vanilla camera is not bound to the entity (sleeping).
    bool  hasView   = false;
    float viewX     = 0.0f;
    float viewY     = 0.0f;
    float viewZ     = 0.0f;
    float viewYaw   = 0.0f;
    float viewPitch = 0.0f;
};

using core::format::PlaybackChunkMeta;
using core::format::PlaybackMeta;

// Identity assigned to the synthetic recorded-local-player entity, shared with ReplaySession so
// packet fields referencing the real local player's ActorUniqueID can be remapped consistently.
inline constexpr ActorUniqueID RecordedPlayerUniqueId{core::protocol::kRecordedPlayerUniqueId};

class Recorder final : public ports::IRecordingBackend, public integration::ICompatRecorderSource {
private:
    struct HudItemCache;
    enum class SnapshotCaptureResult { Success, NotReady, Failed };
    struct SnapshotDimension {
        DimensionType id{};
        int32_t       minHeight{};
        int32_t       maxHeight{};
        std::string   name;
    };
    // A portable column whose serialization waits for the tick flush, where it can run off the coroutine and in
    // parallel.
    struct DeferredCompletedChunk {
        ChunkPos                    pos;
        DimensionType               dimensionId{};
        int                         minimumSubChunkY{};
        std::shared_ptr<LevelChunk> chunk;
    };
    // Marks the timeline slot of a DeferredCompletedChunk inside mPendingGamePackets.
    static constexpr int32_t DeferredChunkPacketId = -1;
    // A column's packets from the previous snapshot, reused while the same column object shows no change.
    struct SnapshotColumnCacheEntry {
        std::weak_ptr<LevelChunk>         chunk;
        uint64_t                          subChunkFingerprint{};
        uint64_t                          chunkFingerprint{};
        std::shared_ptr<LevelChunkPacket> levelChunk;
        std::shared_ptr<SubChunkPacket>   subChunk;
        std::string                       persistentChunk;
    };
    struct SnapshotColumn {
        ChunkPos                    pos;
        std::shared_ptr<LevelChunk> chunk;
        // A copy, so a background job never reads the live cache.
        std::optional<SnapshotColumnCacheEntry> cached;
        bool                                    packetDirty{};
    };
    struct SnapshotColumnResult {
        std::shared_ptr<LevelChunkPacket> levelChunk;
        std::shared_ptr<SubChunkPacket>   subChunk;
        std::string                       persistentChunk;
        // Read before serializing, so a change that lands during serialization shows up as a mismatch.
        uint64_t    subChunkFingerprint{};
        uint64_t    chunkFingerprint{};
        std::string error;
        bool        done{};
    };
    // The terrain half of a snapshot. Columns and results are index-aligned; workers claim columns through next.
    struct SnapshotColumnsJob {
        Player*                           player{};
        PlaybackView                      view;
        PlaybackCameraSample              camera;
        DimensionType                     dimension{};
        int                               minHeight{};
        int                               maxHeight{};
        std::string                       dimensionName;
        Block const*                      air{};
        std::vector<SnapshotColumn>       columns;
        std::vector<SnapshotColumnResult> results;
        // Dirty marks this capture consumed; they go back to the pending set unless the snapshot commits.
        std::unordered_set<ChunkPos> dirtyTaken;
        // A sliced job records a column error and moves on; its final pass decides what the error means.
        bool                  stopOnError{true};
        bool                  finalPass{};
        bool                  initial{};
        std::atomic<size_t>   next{0};
        std::atomic<uint64_t> sliceDeadlineNs{0}; // 0 means no deadline
        // Sliced jobs only: pool threads that join the client thread in each slice.
        size_t   sliceHelpers{};
        int      slices{};
        uint64_t sliceTotalNs{};
        uint64_t sliceMaxNs{};
        uint64_t launchCostNs{};
        // Copied off the background job when the final pass replaces it. The final pass does not inherit the
        // background dirty set: a matching fingerprint already has those bytes, and marks that have not landed yet
        // stay carried for the next snapshot.
        int                                 backgroundSlices{};
        uint64_t                            backgroundSliceTotalNs{};
        uint64_t                            backgroundSliceMaxNs{};
        uint64_t                            backgroundLaunchCostNs{};
        size_t                              backgroundColumns{};
        std::unordered_set<ChunkPos>        backgroundDirty;
        std::chrono::steady_clock::duration barrierWait{};

        SnapshotColumnsJob()                                     = default;
        SnapshotColumnsJob(SnapshotColumnsJob const&)            = delete;
        SnapshotColumnsJob& operator=(SnapshotColumnsJob const&) = delete;
    };

    std::unique_ptr<playback::io::packs::PackEmbedWorker> mPackWorker;

    std::vector<std::shared_ptr<LevelChunkPacket>> mSnapshotLevelChunks;
    std::vector<std::shared_ptr<SubChunkPacket>>   mSnapshotSubChunks;
    std::vector<std::string>                       mSnapshotPersistentChunks;
    std::vector<PlaybackSerializedGamePacket>      mSnapshotConfigurationPackets;
    std::vector<PlaybackSerializedGamePacket>      mSnapshotEntityPackets;
    std::optional<std::string>                     mSnapshotLocalPlayerPayload;
    // Client thread only. Replaced only by a successful capture; a failed one returns its dirty marks.
    std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> mSnapshotColumnCache;
    std::optional<DimensionType>                           mSnapshotColumnCacheDimension;
    // Columns touched by terrain packets since the last capture; taken under the chunk mutation barrier.
    std::unordered_set<ChunkPos> mSnapshotDirtyColumns;
    std::mutex                   mSnapshotDirtyColumnsMutex;
    // A packet can be marked before its change lands, so dirty columns stay dirty for one more capture.
    std::unordered_set<ChunkPos> mSnapshotCarriedDirtyColumns;
    // Chunk rotation terrain serialized in the background while ticks keep going into the current chunk.
    std::unique_ptr<SnapshotColumnsJob>       mRotationJob;
    core::recording::ConfigurationPacketStore mConfigurationStore;
    // Original login packet wins. A synthesized registry is dropped when the next recording starts.
    enum class ItemRegistrySource : uint8_t { None, Original, Synthetic };
    ItemRegistrySource                        mItemRegistrySource{ItemRegistrySource::None};
    int                                       mItemRegistryItems{};
    int                                       mItemRegistryCustom{};
    int                                       mItemRegistryComponentBased{};
    bool                                      mRecordingSyntheticItemRegistry{false};
    std::vector<PlaybackSerializedGamePacket> mPendingGamePackets;
    // One entry per DeferredChunkPacketId slot in mPendingGamePackets, in the same order.
    std::vector<DeferredCompletedChunk>                       mDeferredCompletedChunks;
    std::optional<int32_t>                                    mStagingDimensionId;
    std::vector<PlaybackSerializedGamePacket>                 mDimensionTransitionPackets;
    std::vector<DeferredCompletedChunk>                       mDimensionTransitionDeferred;
    std::vector<std::string>                                  mDimensionTransitionPersistentChunks;
    std::vector<core::format::PersistentBlockUpdateEntry>     mDimensionTransitionPersistentBlockUpdates;
    std::optional<int32_t>                                    mDimensionTransitionPersistentBlockDimension;
    std::vector<core::format::PersistentItemUpdateEntry>      mDimensionTransitionPersistentItemUpdates;
    core::recording::DeferredSensitivePacketQueue             mDeferredSensitivePackets;
    std::vector<std::string>                                  mPendingPersistentChunks;
    std::vector<core::format::PersistentBlockUpdateEntry>     mPendingPersistentBlockUpdates;
    std::optional<int32_t>                                    mPendingPersistentBlockDimension;
    std::vector<core::format::PersistentItemUpdateEntry>      mPendingPersistentItemUpdates;
    mutable std::mutex                                        mPendingGamePacketsMutex;
    std::unordered_map<int32_t, std::unordered_set<ChunkPos>> mPendingPortableChunks;
    std::mutex                                                mPendingPortableChunksMutex;
    core::recording::EntityMovementTracker                    mEntityMovementTracker;
    std::optional<ActorUniqueID>                              mRecordedLocalPlayerId;
    std::optional<ActorRuntimeID>                             mRecordedLocalPlayerRuntimeId;
    std::optional<mce::UUID>                                  mRecordedLocalPlayerUuid;
    std::optional<std::string>                                mLastLocalPlayerDataPacket;
    std::string                                               mLocalPlayerDataScratch;
    std::optional<PlaybackSetEquipmentPacket>                 mLastLocalPlayerEquipmentPacket;
    std::optional<int>                                        mLastLocalPlayerSwingTime;
    bool                                                      mLocalFormOpen{};
    // Inventory slots 0-35, armor, offhand, attributes and the selected slot. Must stay >= Recorder.cpp HudCacheSize.
    std::array<std::optional<std::string>, 48> mLastLocalHudPackets;
    // Last item written for inventory slots 0-35, armor and the offhand. Unchanged slots skip serialization.
    std::unique_ptr<HudItemCache> mLastLocalHudItems;
    int                           mLastLocalSelectedSlot{-1};
    std::array<float, 18>         mLastLocalAttributeValues{};
    bool                          mLastLocalAttributeValuesValid{};
    int                           mLastLocalGameTypeValue{-1};
    std::optional<std::string>    mLastLocalGameTypePacket;
    // Map id whose full data was last written for the main hand and the offhand.
    std::array<std::optional<int64_t>, 2> mLastLocalHeldMapIds;
    std::optional<PlaybackView>           mSnapshotView;
    std::optional<PlaybackCameraSample>   mSnapshotCamera;
    std::optional<SnapshotDimension>      mSnapshotDimension;

    std::optional<DimensionType>        mRecordingDimension;
    std::string                         mSnapshotFailure;
    std::chrono::steady_clock::duration mLongestSnapshotStall{};

    std::atomic<visuals::ReplayThumbnailCaptureProvider*> mThumbnailCaptureProvider{};
    std::atomic<bool>                                     mBackendSessionActive{false};
    // When the recording player arrived in the dimension that snapshot is for.
    std::chrono::steady_clock::time_point mDimensionEnteredAt{};

    // Snapshot and chunk flush workers; created on first use, client thread only.
    std::unique_ptr<ll::thread::ThreadPoolExecutor> mWorkerPool;

    // Declared last so ~RecordingEngine() runs before any backend state it calls into is destroyed.
    core::recording::RecordingEngine mEngine;

private:
    // A rotation job still unfinished after this many slices finishes its remaining columns in one slice.
    static constexpr int ROTATION_JOB_MAX_SLICES = 100;

    [[nodiscard]] bool isCapturingPackets() const noexcept {
        return mBackendSessionActive.load(std::memory_order_acquire) && !mEngine.isPaused();
    }

    void resetBackendCaches(bool startingNewRecording);

    // Walks the loaded columns under the mutation barrier. Cached entries are copied when their dimension matches.
    [[nodiscard]] SnapshotCaptureResult prepareSnapshotColumns(
        SnapshotColumnsJob&                                           job,
        std::chrono::steady_clock::duration&                          barrierWait,
        std::chrono::milliseconds                                     barrierTimeout,
        std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> const* cache,
        std::optional<DimensionType>                                  cacheDimension,
        std::unordered_set<ChunkPos> const*                           carriedDirty
    );

    static void serializeSnapshotColumns(SnapshotColumnsJob& job);

    // Runs work on up to `helpers` pool threads and the calling thread, and returns once all of them finish.
    void runParallel(size_t helpers, std::function<void()> const& work);

    // Serializes the unfinished columns on worker threads and the client thread, and waits for them.
    void runSnapshotColumns(SnapshotColumnsJob& job);

    [[nodiscard]] SnapshotCaptureResult finishSnapshotColumns(SnapshotColumnsJob& job);

    [[nodiscard]] SnapshotCaptureResult launchRotationSnapshot(std::chrono::milliseconds barrierTimeout);

    // One bounded slice of the rotation job; true once every column has been claimed.
    [[nodiscard]] bool runRotationSlice();

    // Replaces the background job with a sliced final pass. On failure the background job is put back.
    [[nodiscard]] SnapshotCaptureResult beginSnapshotFinalPass();

    [[nodiscard]] SnapshotCaptureResult finishRotationSnapshot(std::chrono::steady_clock::duration& barrierWait);

    void restoreSnapshotDirtyColumns(SnapshotColumnsJob& job);

    [[nodiscard]] bool commitChunkSnapshot(
        std::chrono::steady_clock::duration captureElapsed,
        std::chrono::steady_clock::duration barrierWait
    );

    // Drops the queued column packets of the columns the job holds. Their subchunk packets stay queued.
    void dropPendingSnapshotColumnPackets(SnapshotColumnsJob const& job);
    // Drops the queued packets that spawn an actor. The snapshot being written has every actor alive right now.
    void dropPendingSpawnPackets();

    void resetChunkSnapshot();

    void resetSnapshotColumnCache();

    void markSnapshotColumnDirty(ChunkPos const& pos);

    void markSnapshotColumnsDirty(Packet const& packet);

    void recordConfigurationPacket(
        Packet const&                   packet,
        PacketLifecycleSemantics const& semantics,
        std::string_view                payload = {}
    );

    void ensureRecordedItemRegistry(::Level& level);

    void recordSpawnedActor(ActorRuntimeID runtimeId, Packet const& fallbackPacket);

    void recordLevelChunkPacket(LevelChunkPacket const& packet, std::string_view payload);

    void resolveDeferredCompletedChunks(
        std::vector<PlaybackSerializedGamePacket>& pending,
        std::vector<DeferredCompletedChunk>&       deferred
    );

    [[nodiscard]] static bool serializeDeferredCompletedChunk(
        DeferredCompletedChunk const& job,
        Block const&                  air,
        SaveContext const&            saveContext,
        std::string&                  levelChunkPayload,
        std::string&                  subChunkPayload,
        std::string&                  persistentChunkPayload
    );

    [[nodiscard]] static std::string encodePersistentColumnFromPackets(
        ChunkPos const&         pos,
        int32_t                 dimensionId,
        int                     minimumSubChunkY,
        LevelChunkPacket const& levelPacket,
        SubChunkPacket const&   subChunkPacket
    );

    [[nodiscard]] ports::LocalPlayerRemapSpec buildLiveLocalRemapSpec(LocalPlayer const* localPlayer) const noexcept;

    void clearDimensionTransitionStagingLocked();

    void drainPendingPersistentUpdates(ports::RecordingTickDelta& out);

    void
    appendLocalPersistentItemUpdates(Packet const& packet, std::vector<core::format::PersistentItemUpdateEntry>& out);

public:
    Recorder();
    ~Recorder() override;

    Recorder(Recorder const&)            = delete;
    Recorder& operator=(Recorder const&) = delete;
    Recorder(Recorder&&)                 = delete;
    Recorder& operator=(Recorder&&)      = delete;

    [[nodiscard]] core::recording::RecordingEngine&       engine() noexcept { return mEngine; }
    [[nodiscard]] core::recording::RecordingEngine const& engine() const noexcept { return mEngine; }
    [[nodiscard]] ports::IRecordingSession&               recordingSession() noexcept { return mEngine; }
    [[nodiscard]] ports::IRecordingSession const&         recordingSession() const noexcept { return mEngine; }

    [[nodiscard]] bool isActive() const { return mEngine.isActive(); }

    [[nodiscard]] bool isPaused() const { return mEngine.isPaused(); }

    // integration::ICompatRecorderSource overrides.
    [[nodiscard]] bool    isRecordingActive() const noexcept override { return isActive(); }
    [[nodiscard]] bool    isRecordingPaused() const noexcept override { return isPaused(); }
    [[nodiscard]] int64_t recordingCurrentTick() const noexcept override { return getCurrentTick(); }

    // Client thread only; true until the recording thumbnail frame has been taken, so overlays can stay out of it.
    [[nodiscard]] bool isThumbnailPending() const { return mEngine.isThumbnailPending(); }
    // Stops advancing while paused.
    [[nodiscard]] int     recordedTicks() const { return mEngine.recordedTicks(); }
    [[nodiscard]] int64_t getCurrentTick() const noexcept { return mEngine.getCurrentTick(); }

    void start();
    void pause();
    // Saves directly under a timestamp name, including a recording still waiting for a name.
    void stop();
    // Stops and deletes everything recorded so far.
    void discard();

    // Stops but keeps the data until savePendingRecording or discardPendingRecording.
    [[nodiscard]] bool finishToPending();
    [[nodiscard]] bool hasPendingRecording() const { return mEngine.hasPendingRecording(); }
    // Client thread only.
    [[nodiscard]] std::string pendingRecordingName() const { return mEngine.pendingRecordingName(); }
    // An empty name keeps the timestamp name; false keeps the data pending.
    [[nodiscard]] bool savePendingRecording(std::string_view name);
    void               discardPendingRecording();

    // Blocks until the last stopped recording has been written to its replay file.
    void waitForExport();

    void setThumbnailCaptureProvider(visuals::ReplayThumbnailCaptureProvider* provider) {
        mThumbnailCaptureProvider.store(provider, std::memory_order_release);
    }

    // ports::IRecordingBackend overrides implemented in Recorder.cpp.
    [[nodiscard]] ports::RecordingBackendCapabilities capabilities() const noexcept override;
    [[nodiscard]] bool                                isReplayMode() const noexcept override;
    [[nodiscard]] bool                                isInWorld() const noexcept override;
    [[nodiscard]] bool                                isInWorldForThumbnail() const noexcept override;
    [[nodiscard]] std::string                         currentWorldName() const override;
    [[nodiscard]] ports::RecordingDimensionInfo       currentDimension() const override;
    [[nodiscard]] int64_t                             currentLocalPlayerRuntimeId() const override;
    [[nodiscard]] ports::LivePose                     readLivePose() const override;
    [[nodiscard]] int                                 localViewSampleRate() const noexcept override;
    void                                              setPacketCaptureEnabled(bool enabled) override;
    [[nodiscard]] bool                                hasThumbnailProvider() const noexcept override;
    void                                              requestThumbnailCapture() override;
    void                                              requestThumbnailCapture(uint64_t sessionId) override;
    void                                              cancelThumbnailCapture(uint64_t sessionId) override;
    [[nodiscard]] bool saveCapturedThumbnailPng(std::filesystem::path const& outPath) override;
    [[nodiscard]] bool saveCapturedThumbnailPng(uint64_t sessionId, std::filesystem::path const& outPath) override;
    void               onRecordingStarted(std::filesystem::path const& stagingDir) override;
    void               onRecordingStarted(
                      std::filesystem::path const&           stagingDir,
                      ports::RecordingSessionIdentity const& session
                  ) override;
    void                                        onRecordingStopped() override;
    void                                        onRecordingAborted() override;
    void                                        onRecordingFailed(std::string_view reason) override;
    void                                        onPendingRecordingDiscarded() override;
    [[nodiscard]] ports::RecordingPackExportJob takePackExportJob() override;
    // Joins the worker threads before the mod unloads; the next snapshot creates them again.
    void releaseWorkerPool() override;

    // ports::IRecordingBackend overrides for Wave 2 (RecorderSnapshot.cpp).
    void onSnapshotConfigurationPackets(std::vector<core::format::SerializedPacket> const& packets) override;
    [[nodiscard]] ports::RecordingSnapshotStatus stepInitialSnapshot(
        ports::RecordingSnapshotBundle& out,
        bool                            finishNow,
        bool                            pendingDimensionSnapshot,
        std::string*                    error
    ) override;
    [[nodiscard]] bool beginRotationSnapshot(std::string* error) override;
    [[nodiscard]] ports::RecordingSnapshotStatus
         stepRotationSnapshot(ports::RecordingSnapshotBundle& out, bool finalPass, std::string* error) override;
    void discardRotationSnapshot() override;
    [[nodiscard]] bool isDimensionLoading() const override;

    // ports::IRecordingBackend overrides for Wave 2 (RecorderPackets.cpp).
    void beginDimensionTransitionStaging(int32_t targetDimensionId) override;
    void abortDimensionTransitionStaging() override;
    void partitionDimensionTransition(int32_t oldDimensionId, int32_t newDimensionId, bool keepOldPackets) override;
    void commitDimensionTransition(int32_t newDimensionId) override;
    void onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId) override;
    void flushDeferredTerrainBeforeTick(
        std::vector<core::format::SerializedPacket>& packets,
        std::vector<std::string>&                    persistentChunks
    ) override;
    void collectPendingPacketsDelta(ports::RecordingTickDelta& out) override;

    // ports::IRecordingBackend overrides for Wave 2 (RecorderLocalPlayer.cpp).
    [[nodiscard]] ports::RecordingViewRotation readLocalViewRotation() const override;
    void                                       collectTickStateDelta(ports::RecordingTickDelta& out) override;
    void                                       clearTickStateCaches() override;

    // Every packet the client handles, around its handler.
    void recordReceivedPacket(Packet const& packet, std::string_view payload);

    void recordHandledPacket(Packet const& packet);

    // A payload is the packet as received; it is kept instead of writing the decoded packet back out.
    void recordGamePacket(Packet const& packet, std::string_view payload = {});

    void recordMemorySound(
        std::string_view soundName,
        char const*      data,
        size_t           dataSize,
        bool             is3D,
        float            minDistance,
        float            maxDistance,
        float            volume,
        float            pitch,
        bool             useLegacyMaxDistance,
        bool             isTTS
    );

    bool recordModData(
        std::string_view         name,
        uint32_t                 kind,
        uint32_t                 version,
        int64_t                  actorRuntimeId,
        std::span<uint8_t const> payload
    ) override;

    void recordCompletedChunk(ChunkPos const& pos, Dimension const& dimension);

    // Called after every rendered frame with the frame's partial tick.
    void recordLocalViewFrame(float alpha);

    void endTick(bool close);

public:
    [[nodiscard]] static Recorder& getInstance() {
        static Recorder instance;
        return instance;
    }
};

class ReplayExporter {
private:
    static std::optional<PlaybackMeta> tryReadMeta(std::filesystem::path const& file);

public:
    static bool exportReplay(
        std::filesystem::path const& recordDir,
        std::filesystem::path const& outputFile,
        std::string_view             name
    );
};

[[nodiscard]] bool hookNetwork(bool);

// Last FOV (degrees) the renderer used for the player's view while recording hooks were installed; 0 before the first
// frame.
[[nodiscard]] float latestRenderedFov() noexcept;

} // namespace playback::record
