#include "playback/platform/android/mc/ChunkInjectionQueue.h"
#include "playback/platform/android/mc/TerrainReconstruction.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"

#include <chrono>
#include <utility>

namespace playback::platform::android::mc {
namespace {

using core::format::ByteBuffer;
using Status                  = game::world::ChunkDrainStatus;
constexpr size_t kPacketLimit = 32u * 1024u * 1024u;

bool validColumn(int64_t x, int64_t z) {
    constexpr auto low  = INT32_MIN / 16;
    constexpr auto high = INT32_MAX / 16;
    return x >= low && x <= high && z >= low && z <= high;
}

} // namespace

bool validateSubChunkPayload(game::SubChunkPayload const& p, std::string* error) {
    char const* reason = nullptr;
    if (p.dimensionId < 0) reason = "Negative dimension";
    else if (!validColumn(p.chunkX, p.chunkZ)) reason = "Chunk block bounds overflow";
    else if (!p.heightMapBytes.empty() && p.heightMapBytes.size() != 256) reason = "Expected a 16x16 height map";
    else if (p.serializedBytes.size() > kPacketLimit - 306) reason = "Subchunk exceeds packet budget";
    if (error) *error = reason ? reason : "";
    return !reason;
}

std::string buildSubChunkWirePacket(game::SubChunkPayload const& p, SubChunkWireLayout layout) {
    if (!validateSubChunkPayload(p)) return {};
    ByteBuffer buf;
    buf.writeBool(false); // No blob cache.
    buf.writeVarInt(p.dimensionId);
    bool const cereal = layout == SubChunkWireLayout::Cereal;
    if (cereal) {
        buf.writeUnsignedInt(static_cast<uint32_t>(p.chunkX));
        buf.writeUnsignedInt(static_cast<uint32_t>(p.subChunkY));
        buf.writeUnsignedInt(static_cast<uint32_t>(p.chunkZ));
        buf.writeUnsignedVarInt(1);
    } else {
        buf.writeVarInt(p.chunkX);
        buf.writeVarInt(p.subChunkY);
        buf.writeVarInt(p.chunkZ);
        buf.writeUnsignedInt(1);
    }
    for (int i = 0; i < 3; ++i) buf.writeByte(0); // Offset from center.
    bool const data = !p.serializedBytes.empty();
    buf.writeByte(data ? 1 : 6); // Success / SuccessAllAir.
    if (cereal) buf.writeBool(data);
    else if (!data) buf.writeUnsignedVarInt(0);
    if (data) {
        buf.writeUnsignedVarInt(static_cast<uint32_t>(p.serializedBytes.size()));
        buf.write(p.serializedBytes.data(), p.serializedBytes.size());
    }
    bool const map = !p.heightMapBytes.empty();
    buf.writeByte(map ? 1 : 0);
    if (cereal) buf.writeBool(map);
    if (map) {
        for (size_t row = 0; row < 16; ++row) {
            if (cereal) buf.writeUnsignedVarInt(16);
            buf.write(p.heightMapBytes.data() + row * 16, 16);
        }
    }
    buf.writeByte(0); // No render height map.
    if (cereal) {
        buf.writeBool(false);
        buf.writeBool(false); // No blob id.
    }
    return std::move(buf.mBuffer);
}

bool ChunkInjectionQueue::parse(int32_t dim, Packet& packet) {
    auto const& data = packet.data;
    if (data.serializationMode || data.payload.empty() || data.payload.size() > kPacketLimit) return false;
    auto const decoded = decodeTerrainPacket(data.packetId, data.payload);
    if (!decoded || decoded->summary.dimensionId != dim) return false;
    if (data.packetId == core::protocol::PacketIds::FullChunkData) {
        auto const& s = decoded->summary;
        if (!validColumn(s.chunkX, s.chunkZ)) return false;
        packet.columns.try_emplace(Column{dim, s.chunkX, s.chunkZ});
    }
    for (auto const& [cx, sy, cz] : decoded->sections) {
        if (!validColumn(cx, cz) || !std::in_range<int8_t>(sy)) return false;
        packet.columns[{dim, cx, cz}].insert(static_cast<int8_t>(sy));
    }
    return true;
}

bool ChunkInjectionQueue::enqueue(int32_t dim, std::vector<game::SerializedPacketData> packets, bool snapshot) {
    if (dim < 0 || (packets.empty() && !snapshot)) return false;
    std::deque<Packet> staged;
    for (auto& data : packets) {
        auto& packet = staged.emplace_back(Packet{std::move(data), {}});
        if (!parse(dim, packet)) return false;
    }
    if (snapshot) {
        cancel();
        mSnapshotPending = !staged.empty();
        mPackets.swap(staged);
    } else {
        for (auto& packet : staged) mPackets.push_back(std::move(packet));
    }
    return true;
}

bool ChunkInjectionQueue::complete(
    Column const&             column,
    std::set<int8_t> const&   sections,
    ChunkDispatchHooks const& hooks
) {
    auto const [dim, x, z] = column;
    auto const generation  = mGeneration;
    for (auto sy : sections) {
        auto& received = mReceipts[column];
        if (received.contains(sy)) continue;
        if (!hooks.notifySubChunk || !hooks.notifySubChunk(dim, x, z, sy) || generation != mGeneration) return false;
        received.insert(sy);
    }
    if (!mBulk) return hooks.markDirty && hooks.markDirty(dim, x, z);
    mLanding.insert(column);
    return true;
}

Status ChunkInjectionQueue::drain(
    std::optional<int64_t>    deadline,
    bool                      exportSeek,
    int64_t                   now,
    ChunkDispatchHooks const& hooks
) try {
    using Clock        = std::chrono::steady_clock;
    auto const start   = Clock::now();
    auto const expired = [&] {
        if (!deadline) return false;
        auto const elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
        return now >= *deadline
            || static_cast<uint64_t>(elapsed) >= static_cast<uint64_t>(*deadline) - static_cast<uint64_t>(now);
    };
    auto const generation = mGeneration;
    auto const fail       = [&] {
        if (generation != mGeneration) return holdsReplay() ? Status::HoldsReplay : Status::Idle;
        cancel();
        return Status::Failed;
    };
    if (mPackets.empty() && mPending.empty() && (mBulk || mLanding.empty())) return Status::Idle;
    size_t budget = exportSeek || mBulk ? 256 : 32;
    while (!mPackets.empty() && budget && !expired()) {
        // Dispatch may synchronously cancel or replace this snapshot. Keep the borrowed bytes alive.
        auto packet = std::move(mPackets.front());
        mPackets.pop_front();
        if (!hooks.dispatchPacket || !hooks.dispatchPacket(packet.data.packetId, packet.data.payload)
            || generation != mGeneration)
            return fail();
        for (auto& [column, sections] : packet.columns) mPending[column].merge(sections);
        --budget;
    }
    // Native LevelChunk dispatch may create the column asynchronously. Never replay the packet while waiting.
    for (auto it = mPending.begin(); it != mPending.end() && !expired();) {
        auto const [dim, x, z] = it->first;
        if (!hooks.isChunkResident) return fail();
        bool const resident = hooks.isChunkResident(dim, x, z);
        if (generation != mGeneration) return fail();
        if (!resident) {
            auto const since = mWaitingSince.try_emplace(it->first, now).first->second;
            if (now >= since && static_cast<uint64_t>(now) - static_cast<uint64_t>(since) >= 10'000'000'000ull)
                return fail();
            ++it;
            continue;
        }
        if (!complete(it->first, it->second, hooks) || generation != mGeneration) return fail();
        mWaitingSince.erase(it->first);
        if (!mBulk) mLanding.erase(it->first);
        it = mPending.erase(it);
    }
    while (!mBulk && !mLanding.empty() && !expired()) {
        auto const [dim, x, z] = *mLanding.begin();
        if (!hooks.markDirty || !hooks.markDirty(dim, x, z) || generation != mGeneration) return fail();
        mLanding.erase(mLanding.begin());
    }
    if (!mPackets.empty() || !mPending.empty() || (!mBulk && !mLanding.empty()))
        return holdsReplay() ? Status::HoldsReplay : Status::StreamingContinue;
    bool const snapshot = std::exchange(mSnapshotPending, false);
    return snapshot && !exportSeek && !mBulk ? Status::CompletedYieldOneTick : Status::Completed;
} catch (...) {
    cancel();
    return Status::Failed;
}

bool ChunkInjectionQueue::flushLanding(int32_t dim, ChunkDispatchHooks const& hooks) {
    if (dim < 0) return false;
    auto const generation = mGeneration;
    for (auto it = mLanding.begin(); it != mLanding.end();) {
        auto const [id, x, z] = *it;
        if (id != dim) {
            ++it;
            continue;
        }
        if (!hooks.markDirty || !hooks.markDirty(id, x, z) || generation != mGeneration) return false;
        it = mLanding.erase(it);
    }
    return true;
}

void ChunkInjectionQueue::cancel() {
    ++mGeneration;
    mPackets.clear();
    mPending.clear();
    mReceipts.clear();
    mLanding.clear();
    mWaitingSince.clear();
    mSnapshotPending = false;
}

void ChunkInjectionQueue::resetWorldState() {
    cancel();
    mBulk = false;
}

} // namespace playback::platform::android::mc
