#pragma once

#include "playback/core/protocol/PacketModels.h"
#include "playback/core/protocol/WorldConfiguration.h"
#include "playback/core/recording/RecordingTypes.h"
#include "playback/core/recording/TerrainReconstruction.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace playback::core::recording {

struct WorldSnapshotStepRequest {
    bool                                  finishNow{}, pendingDimensionSnapshot{};
    int32_t                               dimensionId{};
    RecordingSessionIdentity              session{};
    protocol::LocalPlayerRemapSpec        remapSpec{};
    std::vector<format::SerializedPacket> configurationPackets;
    std::optional<RecordingCameraSample>  camera;
    std::chrono::milliseconds             timeBudget{2};
    unsigned                              maxColumnsPerSlice{4};
};
struct WorldSnapshotStepResult : RecordingSnapshotBundle {
    RecordingSnapshotStatus status{RecordingSnapshotStatus::NotReady};
    std::string             error;
    uint64_t                generation{};
};
struct SnapshotCaptureCallbacks : TerrainReconstructCallbacks {
    using Packets = std::vector<format::SerializedPacket>;
    using Columns = std::vector<std::pair<int32_t, int32_t>>;

    std::function<bool()>                                                            isWorldReady;
    std::function<std::optional<LivePoseSample>()>                                   readLocalPose;
    std::function<protocol::DimensionProfile(int32_t)>                               readDimensionProfile;
    std::function<std::optional<std::string>()>                                      synthesizeItemRegistry;
    std::function<std::optional<std::string>()>                                      readDimensionDefinitions;
    std::function<Columns(int32_t, int32_t, int32_t)>                                enumerateLoadedColumns;
    std::function<Packets()>                                                        readConfigurationPackets;
    std::function<Packets(int32_t, protocol::LocalPlayerRemapSpec const&)>           captureActorSpawns;
    std::function<std::optional<std::string>(protocol::LocalPlayerRemapSpec const&)> captureLocalPlayer;
};

// Calls are serialized by the provider. No borrowed native objects survive a step.
class SnapshotStepper {
    using Request = WorldSnapshotStepRequest;
    using Result  = WorldSnapshotStepResult;

public:
    Result stepInitial(Request const&, SnapshotCaptureCallbacks const&);
    bool   beginRotation(Request const&);
    Result stepRotation(Request const&, bool finalPass, SnapshotCaptureCallbacks const&);
    void   discardRotation();
    void   resetActiveJob();
    void   markColumnDirty(int32_t dimId, int32_t cx, int32_t cz);
    void   markColumnsDirtyFromPacket(uint16_t packetId, std::string_view payload, int32_t currentDimId);
    void   notifyCommitted(Result const&);
    void   invalidateCache();
    void   onSessionChanged(uint64_t sessionId);
    void   onDimensionChanged(int32_t dimId);

private:
    struct Column {
        SerializedColumn        packets;
        std::optional<uint64_t> fingerprint;
    };
    using Key   = std::pair<int32_t, int32_t>;
    using Cache = std::map<Key, std::shared_ptr<Column const>>;
    struct Job {
        bool                              rotation{}, columnsEnumerated{};
        unsigned                          slices{};
        Key                               center{};
        SnapshotCaptureCallbacks::Columns columns;
        std::size_t                       cursor{}, verifyCursor{};
        std::deque<Key>                   dirtyQueue;
        std::set<Key>                     dirtyQueued;
        std::map<Key, unsigned>           dirtyRefreshes;
        Cache                             ready;
    };

    void                     selectWorld(Request const&);
    Result                   step(Request const&, bool finish, SnapshotCaptureCallbacks const&);
    std::optional<uint64_t>  mWorldSession;
    std::optional<int32_t>   mDimension;
    RecordingSessionIdentity mRecording{};
    std::optional<Job>       mJob;
    Cache                    mCommitted;
    std::optional<Cache>     mAwaitingCommit;
    uint64_t                 mGeneration{};
};

} // namespace playback::core::recording
