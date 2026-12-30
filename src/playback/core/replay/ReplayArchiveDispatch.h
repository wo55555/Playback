#pragma once

#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/protocol/PacketModels.h"
#include "playback/core/replay/DeferredSeekMoveCoalescer.h"
#include "playback/core/replay/EntityPoseInterpolation.h"
#include "playback/core/replay/ReplayChunkSchedule.h"
#include "playback/core/replay/ReplayConfigPacketFilter.h"
#include "playback/core/replay/ReplayEntityQueries.h"
#include "playback/core/replay/ReplayEntityRoster.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayModDataRouter.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/replay/WorldDriverTypes.h"
#include "playback/keyframe/CameraRenderState.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playback::core::replay {

struct TerrainCoverage {
    std::set<std::tuple<int32_t, int32_t, int32_t>>                    levelChunks;
    std::unordered_set<protocol::SubChunkCoord, protocol::SubChunkCoordHash> subChunks;
};

class WorldDriver;

// Coordinates archive reads and dispatches committed batches to the world driver.
class ReplayArchiveDispatch {
public:
    ReplayArchiveDispatch()  = default;
    ~ReplayArchiveDispatch() = default;

    ReplayArchiveDispatch(ReplayArchiveDispatch const&)            = delete;
    ReplayArchiveDispatch& operator=(ReplayArchiveDispatch const&) = delete;
    ReplayArchiveDispatch(ReplayArchiveDispatch&&)                 = delete;
    ReplayArchiveDispatch& operator=(ReplayArchiveDispatch&&)      = delete;

    [[nodiscard]] bool open(
        std::filesystem::path const& filePath,
        std::string_view             runtimeGameVersion,
        int                          runtimeProtocolVersion,
        std::string*                 error = nullptr
    );
    void close() noexcept;

    [[nodiscard]] bool                                                isOpen() const noexcept;
    [[nodiscard]] std::filesystem::path const&                        filePath() const noexcept;
    [[nodiscard]] format::PlaybackMeta const&                         meta() const noexcept;
    [[nodiscard]] format::PlaybackSnapshotContext const&              initialContext() const noexcept;
    [[nodiscard]] std::vector<format::PlaybackSnapshotContext> const& snapshotContexts() const noexcept;
    [[nodiscard]] format::ReplayCompatibilityReport const&            compatibilityReport() const noexcept;
    [[nodiscard]] ReplayChunkSchedule const&                          schedule() const noexcept;
    [[nodiscard]] ReplayEntityRoster const&                           roster() const noexcept;
    [[nodiscard]] uint64_t                                            bindingRevision() const noexcept;
    [[nodiscard]] bool                                                usingPersistentChunks() const noexcept;
    [[nodiscard]] bool                                                hasPendingChunkBoundary() const noexcept;
    [[nodiscard]] int                                                 currentChunkIndex() const noexcept;
    [[nodiscard]] int                                                 chunkCount() const noexcept;
    [[nodiscard]] bool                                                hasDeferredSnapshot() const noexcept;
    [[nodiscard]] bool                                                hasInterruptedTick() const noexcept;
    [[nodiscard]] bool                                                nextChunkForcesSnapshot() const noexcept;
    [[nodiscard]] int                                                 currentTick() const noexcept;
    [[nodiscard]] int                                                 appliedTick() const noexcept;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>          initialCameraPose() const noexcept;

    [[nodiscard]] bool
    loadInitialSnapshotPackets(std::vector<format::ReplayPacketEvent>& outPackets, std::string* error = nullptr);
    [[nodiscard]] bool primeInitialSnapshot(WorldDriver& driver, std::string* error = nullptr);
    [[nodiscard]] bool beginChunkSnapshot(int chunkIndex, WorldDriver& driver, std::string* error = nullptr);
    [[nodiscard]] bool flushDeferredSnapshot(WorldDriver& driver, std::string* error = nullptr);
    [[nodiscard]] bool
    stepOneTick(WorldDriver& driver, bool bulkSeek, bool& outReachedEnd, std::string* error = nullptr);
    [[nodiscard]] bool stepTicks(
        int          count,
        WorldDriver& driver,
        bool         bulkSeek          = false,
        std::string* error             = nullptr,
        int*         outCommittedSteps = nullptr,
        bool*        outReachedEnd     = nullptr
    );
    void flushCoalescedSeekMoves(WorldDriver& driver);
    void clearCoalescedSeekMoves() noexcept;
    void clearRecordedPosesForSeek() noexcept;

    // forceSnapshot rebuilds the landing chunk's snapshot even when a plain seek would step forward in place.
    // Mirrors the PC export-initialization seek (forceExportSnapshot).
    struct SeekOptions {
        bool forceSnapshot{false};
        bool exportSeek{false};
    };

    [[nodiscard]] bool seekToTick(int targetTick, WorldDriver& driver, std::string* error = nullptr);
    [[nodiscard]] bool
    seekToTick(int targetTick, WorldDriver& driver, SeekOptions options, std::string* error = nullptr);
    [[nodiscard]] bool resumeSeekToTick(int targetTick, WorldDriver& driver, std::string* error = nullptr);
    [[nodiscard]] bool
    resumeSeekToTick(int targetTick, WorldDriver& driver, SeekOptions options, std::string* error = nullptr);

    // True once the open chunk's timeline is consumed and no later chunk remains.
    [[nodiscard]] bool readersExhausted() const noexcept;

    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(ReplaySampleTime const& time, std::string_view choice) const;
    [[nodiscard]] std::optional<int64_t>               resolveSubjectRawId(std::string_view choice) const;
    [[nodiscard]] std::vector<ReplayPlayerInfo> replayPlayers() const;
    [[nodiscard]] std::vector<ReplayEntityInfo> replayEntities() const;
    [[nodiscard]] std::vector<WorldEntitySnapshot>     snapshotWorldEntities() const;

private:
    friend class Replayer;

    // EntityPoseHistory is move-only. For engine-owned archives, retain only the writes since
    // publication so the retired sampling buffer can catch up outside the session lock.
    struct BufferedPoseHistory : EntityPoseHistory {
        bool                                                 recording{false};
        bool                                                 resetPending{false};
        std::vector<std::function<void(EntityPoseHistory&)>> changes;

        void queuePose(EntityRenderKey key, EntityRenderPose previous, EntityRenderPose current) {
            if (recording) changes.emplace_back([=](auto& h) { h.queuePose(key, previous, current); });
            EntityPoseHistory::queuePose(key, previous, current);
        }
        void queueLocalViewSamples(EntityRenderKey key, std::vector<LocalViewSample> samples) {
            if (recording) changes.emplace_back([=](auto& h) { h.queueLocalViewSamples(key, samples); });
            EntityPoseHistory::queueLocalViewSamples(key, std::move(samples));
        }
        void queueCameraOffset(EntityRenderPosition offset, float fov, std::optional<EntityRenderPose> view) {
            if (recording) changes.emplace_back([=](auto& h) { h.queueCameraOffset(offset, fov, view); });
            EntityPoseHistory::queueCameraOffset(offset, fov, view);
        }
        void commit(int64_t tick) {
            if (recording) changes.emplace_back([=](auto& h) { h.commit(tick); });
            EntityPoseHistory::commit(tick);
        }
        void remove(EntityRenderKey key) {
            if (recording) changes.emplace_back([=](auto& h) { h.remove(key); });
            EntityPoseHistory::remove(key);
        }
        void clear() {
            changes.clear();
            resetPending = recording;
            EntityPoseHistory::clear();
        }
    };

    [[nodiscard]] bool dispatchSnapshot(int chunkIndex, WorldDriver& driver, std::string* error);
    void applyLoadedSnapshot(int chunkIndex, format::ReplaySnapshotBatch const& snap, WorldDriver& driver);
    void dispatchTickBatch(
        format::ReplayTickBatch const& batch,
        WorldDriver&                   driver,
        bool                           bulkSeek,
        std::size_t                    startPacketIndex,
        int                            postTick
    );
    void supplyTerrain(std::span<std::string const> chunks, WorldDriver& driver);
    void dispatchPacket(format::ReplayPacketEvent const& pkt, WorldDriver& driver);
    void dispatchModDataBatch(
        std::span<format::ModChannelDictEntry const> dict,
        std::span<format::ModDataEntry const>        baselines,
        std::span<format::ModDataEntry const>        records,
        int64_t                                      tick,
        bool                                         catchUp,
        WorldDriver&                                 driver
    );
    [[nodiscard]] bool
         stepAndFlushBulkSeek(int steps, int targetTick, bool exportSeek, WorldDriver& driver, std::string* error);
    void clearInFlightTick() noexcept;
    void clearDeferredSnapshot() noexcept;
    void applySnapshotContext(format::PlaybackSnapshotContext const& ctx) noexcept;
    void applyTickPose(format::ReplayTickBatch const& batch);
    void commitRecordedPoses(int64_t tick);
    void clearRecordedPoses() noexcept;
    void queueRecordedPose(int64_t actorUniqueId, EntityRenderPose previous, EntityRenderPose current);
    void queueRecordedCamera(format::ReplayLocalCameraSample const& camera);
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleRecordedPose(int64_t actorUniqueId, ReplaySampleTime const& time, bool recorder) const;

    struct ActorStatusFlags {
        bool sneaking{false};
        bool blocking{false};
        bool usingItem{false};
        bool onFire{false};
        bool sleeping{false};
    };

    void observeSetActorDataFlags(std::string_view payload);

    format::PlaybackArchiveReader     mReader;
    format::ReplayCompatibilityReport mCompatibilityReport{};
    bool                              mUsingPersistentChunks{false};
    bool                              mDuplicateDataItemType{false};
    // Batch-local receipts survive interruption until the same tick resumes.
    std::optional<TerrainCoverage> mTerrainCoverage;
    ReplayChunkSchedule            mSchedule;
    ReplayConfigPacketFilter       mConfigFilter;
    ReplayModDataRouter            mModRouter;
    ReplayMemorySoundCache         mSoundCache;
    DeferredSeekMoveCoalescer      mSeekMoveCoalescer;
    ReplayEntityRoster             mRoster;
    std::size_t                    mCurrentChunkIndex{0};
    bool                           mChunkLoaded{false};
    int                            mCurrentTick{0};
    int                            mAppliedTick{0};
    bool                           mHasDeferredSnapshot{false};
    int                            mDeferredSnapshotChunk{0};
    format::ReplaySnapshotBatch    mDeferredSnapshot{};
    bool                           mWaitingForBoundary{false};
    bool                           mHasInFlightTick{false};
    format::ReplayTickBatch        mInFlightBatch{};
    std::size_t                    mInFlightNextPacketIndex{0};
    int                            mInFlightPostTick{0};
    bool                           mHasLatestPose{false};
    keyframe::CameraRenderState    mLatestPose{};
    // Camera actions are deltas. An in-place seek clears interpolation but keeps the decoded state.
    format::ReplayLocalCameraSample mRecordedCamera{};
    // Owned pose history for the recorded player and every other moved entity. PC keeps this in a process
    // singleton; core owns one per dispatch so two replays cannot share a camera.
    BufferedPoseHistory                            mPoseHistory;
    int64_t                                        mPoseCommitTick{-1};
    std::unordered_map<int64_t, TrackedEntityPose> mEntityPoses;
    std::unordered_map<std::string, int64_t>       mPlayerUuidChoices;
    std::unordered_map<uint64_t, ActorStatusFlags> mActorStatusFlags;
};

} // namespace playback::core::replay
