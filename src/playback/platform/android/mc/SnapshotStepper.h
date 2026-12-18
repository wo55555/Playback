#pragma once

#include "playback/game/World.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace playback::platform::android::mc {

struct SnapshotCaptureCallbacks {
    using Packets = std::vector<game::SerializedPacketData>;
    using Columns = std::vector<std::pair<int32_t, int32_t>>;
    using Range   = std::tuple<int32_t, int32_t, std::string, bool>;

    std::function<bool()>                                                               isWorldReady;
    std::function<std::optional<game::ActorPoseSample>()>                               readLivePose;
    std::function<Range(int32_t)>                                                       readDimensionRange;
    std::function<Packets()>                                                            collectConfigPackets;
    std::function<Columns(int32_t, int32_t, int32_t)>                                   enumerateColumns;
    std::function<std::optional<game::SerializedPacketData>(int32_t, int32_t, int32_t)> serializeLevelChunk;
    std::function<Packets(int32_t, int32_t, int32_t)>                                   serializeSubChunks;
    std::function<Packets(int32_t, game::LocalPlayerRemapData const&)>                  captureActorSpawns;
    std::function<std::optional<std::string>(game::LocalPlayerRemapData const&)>        captureLocalPlayer;
};

// Calls are serialized by the provider. No borrowed native objects survive a step.
class SnapshotStepper {
    using Request = game::WorldSnapshotStepRequest;
    using Result  = game::WorldSnapshotStepResult;

public:
    Result stepInitial(Request const&, SnapshotCaptureCallbacks const&);
    bool   beginRotation(Request const&);
    Result stepRotation(Request const&, bool finalPass, SnapshotCaptureCallbacks const&);
    void   discardRotation();
    void   markColumnDirty(int32_t dimId, int32_t cx, int32_t cz);
    void   markColumnsDirtyFromPacket(uint16_t packetId, std::string_view payload, int32_t currentDimId);
    void   notifyCommitted(Result const&);
    void   invalidateCache();
    void   onSessionChanged(uint64_t sessionId);
    void   onDimensionChanged(int32_t dimId);

private:
    struct Column {
        game::SerializedPacketData        level;
        SnapshotCaptureCallbacks::Packets subs;
    };
    using Key   = std::pair<int32_t, int32_t>;
    using Cache = std::map<Key, std::shared_ptr<Column const>>;
    struct Job {
        bool                              rotation{};
        SnapshotCaptureCallbacks::Columns columns;
        size_t                            next{};
        Cache                             staged;
        bool                              started{};
    };

    void                       selectWorld(Request const&);
    Result                     step(Request const&, bool finish, SnapshotCaptureCallbacks const&);
    std::optional<uint64_t>    mWorldSession;
    std::optional<int32_t>     mDimension;
    game::RecordingSessionInfo mRecording{};
    std::optional<Job>         mJob;
    Cache                      mCommitted;
    std::optional<Cache>       mAwaitingCommit;
};

} // namespace playback::platform::android::mc
