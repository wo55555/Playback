#pragma once

#include "playback/game/World.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace playback::platform::android::mc {

struct ChunkDispatchHooks {
    std::function<bool(int32_t, int32_t, int32_t)>         isChunkResident;
    std::function<bool(uint16_t, std::string_view)>        dispatchPacket;
    std::function<bool(int32_t, int32_t, int32_t, int8_t)> notifySubChunk;
    std::function<bool(int32_t, int32_t, int32_t)>         markDirty;
};

[[nodiscard]] bool validateSubChunkPayload(game::SubChunkPayload const& payload, std::string* error = nullptr);
enum class SubChunkWireLayout { Legacy, Cereal };
[[nodiscard]] std::string
buildSubChunkWirePacket(game::SubChunkPayload const& payload, SubChunkWireLayout layout = SubChunkWireLayout::Cereal);

// Game-thread owned. A snapshot replaces all pending work and starts a fresh receipt set.
class ChunkInjectionQueue {
public:
    bool enqueue(int32_t dimensionId, std::vector<game::SerializedPacketData> packets, bool isSnapshot);
    game::world::ChunkDrainStatus drain(
        std::optional<int64_t>    deadlineSteadyNs,
        bool                      isExportSeek,
        int64_t                   nowSteadyNs,
        ChunkDispatchHooks const& hooks
    );
    [[nodiscard]] bool holdsReplay() const noexcept { return mSnapshotPending; }
    [[nodiscard]] bool isSettled() const noexcept { return mPackets.empty() && mPending.empty() && mLanding.empty(); }
    bool               flushLanding(int32_t dimensionId, ChunkDispatchHooks const& hooks);
    void               cancel();
    void               resetWorldState();
    void               setSeekBulkCatchUp(bool active) noexcept { mBulk = active; }

private:
    using Column  = std::tuple<int32_t, int32_t, int32_t>;
    using Columns = std::map<Column, std::set<int8_t>>;
    struct Packet {
        game::SerializedPacketData data;
        Columns                    columns;
    };
    static bool parse(int32_t dimensionId, Packet& packet);
    bool        complete(Column const& column, std::set<int8_t> const& sections, ChunkDispatchHooks const& hooks);

    std::deque<Packet>        mPackets;
    Columns                   mPending;
    Columns                   mReceipts;
    std::set<Column>          mLanding;
    std::map<Column, int64_t> mWaitingSince;
    uint64_t                  mGeneration{};
    bool                      mSnapshotPending{};
    bool                      mBulk{};
};

} // namespace playback::platform::android::mc
