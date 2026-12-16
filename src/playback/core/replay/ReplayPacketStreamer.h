#pragma once

#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/replay/ReplayEntityRoster.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IReplaySession.h"
#include "playback/ports/PacketCodec.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playback::core::replay {

// Shared packet replay streamer decoupling .playback archive decoding, two-phase Void terrain
// wave pacing, and game-thread packet injection from platform replay session adapters.
class ReplayPacketStreamer {
public:
    static constexpr std::size_t kDefaultMaxNormalBatch   = 96u;
    static constexpr std::size_t kDefaultMaxSubChunkBatch = 32u;
    static constexpr int         kMaxInjectInFlight       = 2;
    static constexpr int         kMaxSubChunkWaves        = 12;

    struct SpawnAndCameraSeed {
        int32_t spawnX{0};
        int32_t spawnY{72};
        int32_t spawnZ{0};
        float   camX{0.0f};
        float   camY{73.62f};
        float   camZ{0.0f};
        float   camYaw{0.0f};
        float   camPitch{0.0f};
        float   camFov{70.0f};
    };

    struct QueuedPacket {
        uint16_t    packetId{0};
        std::string payload;
    };

    ReplayPacketStreamer();
    ~ReplayPacketStreamer();

    ReplayPacketStreamer(ReplayPacketStreamer const&)            = delete;
    ReplayPacketStreamer& operator=(ReplayPacketStreamer const&) = delete;
    ReplayPacketStreamer(ReplayPacketStreamer&&)                 = delete;
    ReplayPacketStreamer& operator=(ReplayPacketStreamer&&)      = delete;

    // Static pure helpers
    [[nodiscard]] static bool shouldInjectReplayPacket(uint16_t packetId) noexcept;
    [[nodiscard]] static bool shouldInjectReplayPacket(uint16_t packetId, bool isSnapshot) noexcept;
    [[nodiscard]] static bool isChunkPacketId(uint16_t packetId) noexcept;
    [[nodiscard]] static bool isEntitySpawnPacketId(uint16_t packetId) noexcept;
    [[nodiscard]] static SpawnAndCameraSeed
    computeSafeSpawnAndInitialCamera(std::optional<format::PlaybackSnapshotContext> const& pose) noexcept;

    // Archive lifecycle
    // Kept for existing callers. The active packet codec owns the target wire format.
    void               setTargetGameVersion(std::string_view) noexcept {}
    [[nodiscard]] bool openArchive(std::filesystem::path const& filePath, std::string* outError = nullptr);
    void               close() noexcept;
    [[nodiscard]] bool isOpen() const noexcept;
    [[nodiscard]] format::PlaybackMeta const&                    meta() const noexcept;
    [[nodiscard]] format::ReplayCompatibilityReport              compatibilityReport(int currentProtocolVersion) const;
    [[nodiscard]] std::optional<format::PlaybackSnapshotContext> initialCameraPose() const noexcept;

    // External push-mode lifecycle (used when an external dispatcher feeds snapshots, packets, and entity moves)
    void               beginExternalStream() noexcept;
    void               endExternalStream() noexcept;
    [[nodiscard]] bool hasActiveStream() const noexcept;
    void beginExternalSnapshot(uint64_t currentSubChunkReqCount, format::PlaybackSnapshotContext const& ctx);
    void pushExternalPacket(
        uint16_t         packetId,
        std::string_view payload,
        bool             isConfiguration,
        bool             isLocalPlayer,
        bool             bulkSeek
    );
    void endExternalSnapshot();
    void pushExternalEntityMoves(std::span<format::EntityMoveSample const> moves, int tick, bool snapTeleport);
    void setExternalAppliedTick(int tick) noexcept;

    // Snapshot, seek, tick stepping, and two-phase Void terrain streaming
    [[nodiscard]] bool primeInitialSnapshot(uint64_t currentSubChunkReqCount, std::string* outError = nullptr);
    [[nodiscard]] bool seekToTick(int targetTick, uint64_t currentSubChunkReqCount, std::string* outError = nullptr);
    [[nodiscard]] int  stepTicks(int steps, bool wrappedToStart, uint64_t currentSubChunkReqCount);
    void               tickSubChunkWaves(
                      float                        dtSeconds,
                      uint64_t                     currentSubChunkReqCount,
                      std::span<std::string const> pendingSubChunkRequests = {}
                  );
    void                                    clearPendingQueues() noexcept;
    void                                    resetDimensionScopedState(uint64_t currentSubChunkReqCount) noexcept;
    [[nodiscard]] std::vector<QueuedPacket> popNextInjectBatch(
        std::size_t maxNormal   = kDefaultMaxNormalBatch,
        std::size_t maxSubChunk = kDefaultMaxSubChunkBatch
    );
    void dispatchInjectBatch(ports::IGameRuntime& runtime, bool canInject);

    // Telemetry and state queries
    [[nodiscard]] std::size_t                                pendingNormalCount() const noexcept;
    [[nodiscard]] std::size_t                                pendingSubChunkCount() const noexcept;
    [[nodiscard]] bool                                       isSettled() const noexcept;
    [[nodiscard]] std::size_t                                deferredSnapshotSubChunkCount() const noexcept;
    [[nodiscard]] std::size_t                                indexedSubChunkCount() const noexcept;
    [[nodiscard]] int                                        subChunkWaveCount() const noexcept;
    [[nodiscard]] bool                                       isInitialSnapshotDrained() const noexcept;
    [[nodiscard]] int                                        appliedTick() const noexcept;
    [[nodiscard]] int                                        totalTicks() const noexcept;
    [[nodiscard]] uint64_t                                   injectedOkCount() const noexcept;
    [[nodiscard]] uint64_t                                   injectedFailCount() const noexcept;
    [[nodiscard]] std::optional<keyframe::CameraRenderState> sampleEntityAnchor(std::string_view subject) const;
    [[nodiscard]] std::optional<int64_t>                     resolveSubjectRawId(std::string_view choice) const;
    [[nodiscard]] std::vector<ports::ReplayPlayerInfo>       replayPlayers() const;
    [[nodiscard]] std::vector<ports::ReplayEntityInfo>       replayEntities(float camX, float camY, float camZ) const;
    [[nodiscard]] ReplayEntityRoster const&                  entityRoster() const noexcept { return mEntityRoster; }
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot>    snapshotWorldEntities() const;

private:
    struct InternalQueuedPacket {
        uint16_t    packetId{0};
        std::string payload;
        bool        isInitialSnapshot{false};
        uint64_t    rosterTicket{0};
    };

    struct TrackedEntityPose {
        keyframe::CameraRenderState anchorPose{};
        float                       x{0.0f};
        float                       y{0.0f};
        float                       z{0.0f};
        bool                        isPlayer{false};
    };

    void resetStreamState(bool streamActive) noexcept;
    void resetSubChunkWaveState(uint64_t currentSubChunkReqCount) noexcept;
    void logUnmatchedSubChunkRequest(
        ports::DecodedSubChunkRequest const&             decoded,
        std::vector<ports::SubChunkRequestOffset> const& offsets
    );
    void applySnapshotContext(format::PlaybackSnapshotContext const& ctx) noexcept;
    void applyTickPose(format::ReplayTickBatch const& batch);
    void enqueueFilteredPackets(
        std::vector<format::ReplayPacketEvent> const& events,
        bool                                          isInitialSnapshot,
        bool                                          deferSubChunks,
        bool                                          dropSeekCatchUp = false
    );
    void enqueueEntityMoves(
        std::span<format::EntityMoveSample const> moves,
        int                                       tick,
        bool                                      isInitialSnapshot,
        bool                                      snapTeleport
    );

    std::shared_ptr<std::atomic<bool>> mAlive;
    std::shared_ptr<std::atomic<bool>> mStreamActive;
    std::shared_ptr<std::atomic<int>>  mInjectInFlight;
    std::atomic<uint64_t>              mInjectedOkCount{0};
    std::atomic<uint64_t>              mInjectedFailCount{0};

    format::PlaybackArchiveReader                                                         mArchiveReader;
    std::deque<InternalQueuedPacket>                                                      mPendingInjectQueue;
    std::vector<std::string>                                                              mSnapshotSubChunks;
    std::unordered_map<ports::SubChunkCoord, ports::SubChunkEntryData, ports::SubChunkCoordHash> mSubChunkIndex;
    std::unordered_set<ports::SubChunkCoord, ports::SubChunkCoordHash>                     mAnsweredSubChunks;
    std::deque<std::string>                                                               mQueuedSubChunkRequests;
    std::deque<std::string>                                                               mPendingSubChunkQueue;
    uint64_t                                                                              mSubChunkLastReqCount{0};
    int                                                                                   mSubChunkWaveCount{0};
    float                                          mFallbackSubChunkTimerSec{0.0f};
    bool                                           mFallbackSubChunkDispatched{false};
    bool                                           mSnapshotLevelChunksDone{false};
    bool                                           mSnapshotOrSeekPrimed{false};
    bool                                           mInitialSnapshotQueued{false};
    bool                                           mPhase1DoneLogged{false};
    bool                                           mSubChunkDecodeFailedLogged{false};
    int                                            mSubChunkUnmatchedDiagCount{0};
    std::size_t                                    mInitialSnapshotRemaining{0};
    int                                            mAppliedTick{0};
    bool                                           mHasLatestPose{false};
    keyframe::CameraRenderState                    mLatestPose{};
    std::unordered_map<int64_t, TrackedEntityPose> mEntityPoses;
    mutable std::mutex                             mRosterMutex;
    // Guarded by mRosterMutex; callers must also synchronize stream state externally via ReplayEngine::mMutex.
    ReplayEntityRoster                       mEntityRoster;
    std::unordered_map<std::string, int64_t> mPlayerUuidChoices;

    // Seek and movement encoding need the speculative roster before injection completes.
    struct RosterChange {
        uint64_t                              ticket{};
        format::ReplayPacketEvent             event{};
        std::vector<format::EntityMoveSample> moves;
    };
    struct RosterCheckpoint {
        ReplayEntityRoster           roster;
        decltype(mPlayerUuidChoices) choices;
        std::vector<RosterChange>    changes;
        std::size_t                  pending{};
    };
    std::optional<RosterCheckpoint> mRosterCheckpoint;
    uint64_t                        mNextRosterTicket{};
    void observeRosterPacket(format::ReplayPacketEvent const& evt);
    void observeRosterMoves(std::span<format::EntityMoveSample const> moves, uint64_t ticket = 0);
    void finishRosterTicket(uint64_t ticket, bool accepted);
    std::vector<QueuedPacket> takeInjectBatch(
        std::size_t maxNormal, std::size_t maxSubChunk, std::vector<uint64_t>* tickets
    );
    bool                                     mExternalStreamActive{false};
    bool                                     mInExternalSnapshot{false};
    bool                                     mFirstExternalSnapshotDone{false};
    std::vector<format::ReplayPacketEvent>   mExternalSnapshotBuffer;
};

} // namespace playback::core::replay
