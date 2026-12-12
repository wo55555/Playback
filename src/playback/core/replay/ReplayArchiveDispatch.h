#pragma once

#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/replay/DeferredSeekMoveCoalescer.h"
#include "playback/core/replay/EntityPoseInterpolation.h"
#include "playback/core/replay/ReplayChunkSchedule.h"
#include "playback/core/replay/ReplayConfigPacketFilter.h"
#include "playback/core/replay/ReplayEntityRoster.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayModDataRouter.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IReplayBackend.h"
#include "playback/ports/IReplaySession.h"
#include "playback/ports/ZipArchive.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace playback::core::replay {

// Pure archive-to-backend replay coordinator driving any ports::IReplayBackend from PlaybackArchiveReader.
class ReplayArchiveDispatch {
public:
    ReplayArchiveDispatch()  = default;
    ~ReplayArchiveDispatch() = default;

    ReplayArchiveDispatch(ReplayArchiveDispatch const&)            = delete;
    ReplayArchiveDispatch& operator=(ReplayArchiveDispatch const&) = delete;
    ReplayArchiveDispatch(ReplayArchiveDispatch&&)                 = delete;
    ReplayArchiveDispatch& operator=(ReplayArchiveDispatch&&)      = delete;

    [[nodiscard]] bool open(
        ports::IZipArchive&          zip,
        std::filesystem::path const& filePath,
        std::string_view             runtimeGameVersion,
        int                          runtimeProtocolVersion,
        std::string*                 error = nullptr
    );
    void close() noexcept;

    [[nodiscard]] bool                                       isOpen() const noexcept;
    [[nodiscard]] format::PlaybackMeta const&                meta() const noexcept;
    [[nodiscard]] format::ReplayCompatibilityReport const&   compatibilityReport() const noexcept;
    [[nodiscard]] ReplayChunkSchedule const&                 schedule() const noexcept;
    [[nodiscard]] ReplayEntityRoster const&                  roster() const noexcept;
    [[nodiscard]] int                                        currentTick() const noexcept;
    [[nodiscard]] int                                        appliedTick() const noexcept;
    [[nodiscard]] std::optional<keyframe::CameraRenderState> initialCameraPose() const noexcept;

    [[nodiscard]] bool
    loadInitialSnapshotPackets(std::vector<format::ReplayPacketEvent>& outPackets, std::string* error = nullptr);
    [[nodiscard]] bool primeInitialSnapshot(ports::IReplayBackend& backend, std::string* error = nullptr);
    [[nodiscard]] bool
    stepTicks(int count, ports::IReplayBackend& backend, bool bulkSeek = false, std::string* error = nullptr);

    // forceSnapshot rebuilds the landing chunk's snapshot even when a plain seek would step forward in place.
    // Mirrors the PC export-initialization seek (forceExportSnapshot).
    struct SeekOptions {
        bool forceSnapshot{false};
    };

    [[nodiscard]] bool seekToTick(int targetTick, ports::IReplayBackend& backend, std::string* error = nullptr);
    [[nodiscard]] bool
    seekToTick(int targetTick, ports::IReplayBackend& backend, SeekOptions options, std::string* error = nullptr);

    // True once the open chunk's timeline is consumed and no later chunk remains.
    [[nodiscard]] bool readersExhausted() const noexcept;

    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(ReplaySampleTime const& time, std::string_view choice) const;
    [[nodiscard]] std::optional<int64_t>                  resolveSubjectRawId(std::string_view choice) const;
    [[nodiscard]] std::vector<ports::ReplayPlayerInfo>    replayPlayers() const;
    [[nodiscard]] std::vector<ports::ReplayEntityInfo>    replayEntities() const;
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> snapshotWorldEntities() const;

private:
    struct TrackedEntityPose {
        keyframe::CameraRenderState anchorPose{};
        float                       x{0.0f};
        float                       y{0.0f};
        float                       z{0.0f};
        bool                        isPlayer{false};
    };

    [[nodiscard]] bool dispatchSnapshot(int chunkIndex, ports::IReplayBackend& backend, std::string* error);
    void dispatchTickBatch(format::ReplayTickBatch const& batch, ports::IReplayBackend& backend, bool bulkSeek);
    void dispatchPacket(format::ReplayPacketEvent const& pkt, ports::IReplayBackend& backend);
    void               dispatchModDataBatch(
                      std::span<format::ModChannelDictEntry const> dict,
                      std::span<format::ModDataEntry const>        baselines,
                      std::span<format::ModDataEntry const>        records,
                      int64_t                                      tick,
                      ports::IReplayBackend&                       backend
                  );
    [[nodiscard]] bool stepAndFlushBulkSeek(int steps, ports::IReplayBackend& backend, std::string* error);
    void               applySnapshotContext(format::PlaybackSnapshotContext const& ctx) noexcept;
    void               applyTickPose(format::ReplayTickBatch const& batch);
    void               commitRecordedPoses(int64_t tick);
    void               clearRecordedPoses() noexcept;
    void               queueRecordedPose(int64_t actorUniqueId, EntityRenderPose previous, EntityRenderPose current);
    void               queueRecordedCamera(format::ReplayLocalCameraSample const& camera, bool hasViewPose);
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleRecordedPose(int64_t actorUniqueId, ReplaySampleTime const& time, bool recorder) const;

    ports::IZipArchive*                            mZip{nullptr};
    format::PlaybackArchiveReader                  mReader;
    format::ReplayCompatibilityReport              mCompatibilityReport{};
    ReplayChunkSchedule                            mSchedule;
    ReplayConfigPacketFilter                       mConfigFilter;
    ReplayModDataRouter                            mModRouter;
    ReplayMemorySoundCache                         mSoundCache;
    DeferredSeekMoveCoalescer                      mSeekMoveCoalescer;
    ReplayEntityRoster                             mRoster;
    std::size_t                                    mCurrentChunkIndex{0};
    bool                                           mChunkLoaded{false};
    int                                            mCurrentTick{0};
    int                                            mAppliedTick{0};
    bool                                           mHasLatestPose{false};
    keyframe::CameraRenderState                    mLatestPose{};
    // Owned pose history for the recorded player and every other moved entity. PC keeps this in a process
    // singleton; core owns one per dispatch so two replays cannot share a camera.
    EntityPoseHistory                              mPoseHistory;
    int64_t                                        mPoseCommitTick{-1};
    bool                                           mRecorderPoseCommitted{false};
    std::unordered_map<int64_t, TrackedEntityPose> mEntityPoses;
    std::unordered_map<std::string, int64_t>       mPlayerUuidChoices;
};

} // namespace playback::core::replay
