#include "playback/core/replay/ChunkInjectionQueue.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

namespace playback::core::replay {
namespace {
namespace Id = protocol::PacketIds;
using Status = ChunkDrainStatus;
constexpr size_t kPacketLimit = 32u * 1024u * 1024u;
constexpr uint64_t kWaitLimitNs = 10'000'000'000ull;

bool validColumn(int64_t x, int64_t z) {
    constexpr auto low  = INT32_MIN / 16;
    constexpr auto high = INT32_MAX / 16;
    return x >= low && x <= high && z >= low && z <= high;
}

// Read only framing and addresses. Block data stays in the original packet.
struct Reader {
    std::string_view bytes;

    bool skip(size_t count) {
        if (count > bytes.size()) return false;
        bytes.remove_prefix(count);
        return true;
    }
    bool byte(uint8_t& out) {
        if (bytes.empty()) return false;
        out = static_cast<uint8_t>(bytes.front());
        return skip(1);
    }
    bool flag(bool& out) {
        uint8_t b{};
        if (!byte(b) || b > 1) return false;
        out = b != 0;
        return true;
    }
    bool varUInt(uint32_t& out) {
        out = 0;
        for (unsigned shift = 0; shift <= 28; shift += 7) {
            uint8_t b{};
            if (!byte(b) || (shift == 28 && b > 15)) return false;
            out |= uint32_t(b & 127) << shift;
            if (b < 128) return shift == 0 || b != 0;
        }
        return false;
    }
    bool zigzag(int32_t& out) {
        uint32_t u{};
        if (!varUInt(u)) return false;
        out = static_cast<int32_t>((u >> 1) ^ (0u - (u & 1u)));
        return true;
    }
    bool fixed32(int32_t& out) {
        uint32_t u{};
        for (unsigned shift = 0; shift < 32; shift += 8) {
            uint8_t b{};
            if (!byte(b)) return false;
            u |= uint32_t(b) << shift;
        }
        out = static_cast<int32_t>(u);
        return true;
    }
    bool data(bool allowEmpty) {
        uint32_t size{};
        return varUInt(size) && (allowEmpty || size) && skip(size);
    }
    bool heightMap(bool legacy) {
        uint8_t type{};
        // 0=NoData, 1=HasData, 2=AllTooHigh, 3=AllTooLow, 4=AllCopied
        if (!byte(type) || type > 4) return false;
        if (legacy) return type != 1 || skip(256);
        bool present{};
        if (!flag(present)) return false;
        if (present) {
            for (int row = 0; row < 16; ++row) {
                uint32_t length{};
                if (!varUInt(length) || length > 16 || !skip(length)) return false;
            }
        }
        return true;
    }
};

bool readLevel(Reader r, int32_t dim, ChunkColumnKey& pos) {
    int32_t wireDim{};
    uint32_t count{};
    if (!r.zigzag(pos.x) || !r.zigzag(pos.z) || !validColumn(pos.x, pos.z) || !r.zigzag(wireDim)
        || wireDim != dim || !r.varUInt(count)) return false;
    auto body = [count](Reader in, bool cereal) {
        if (cereal) {
            bool hasLimit{};
            int32_t limit{};
            if (!in.flag(hasLimit) || (hasLimit && !in.zigzag(limit))) return false;
        } else if (count == UINT32_MAX - 1u && !in.skip(sizeof(uint16_t))) return false;
        // Replay packets must be self-contained; the recording's blob cache is unavailable.
        bool cached{}, biomeUpdate{};
        uint32_t hashes{};
        if (!in.flag(cached) || cached || (cereal && (!in.varUInt(hashes) || hashes)) || !in.data(false)) return false;
        return in.bytes.empty() || (cereal && in.flag(biomeUpdate) && in.bytes.empty());
    };
    return body(r, false) || (count < UINT32_MAX - 1u && body(r, true));
}
} // namespace

bool validateSubChunkPayload(SubChunkPayload const& p, std::string* error) {
    char const* reason = nullptr;
    if (p.dimensionId < 0) reason = "Negative dimension";
    else if (!validColumn(p.chunkX, p.chunkZ)) reason = "Chunk block bounds overflow";
    else if (!p.heightMapBytes.empty() && p.heightMapBytes.size() != 256) reason = "Expected a 16x16 height map";
    else if (p.serializedBytes.size() > kPacketLimit - 306) reason = "Subchunk exceeds packet budget";
    if (error) *error = reason ? reason : "";
    return !reason;
}

std::string buildSubChunkWirePacket(SubChunkPayload const& p, SubChunkWireLayout layout) {
    if (!validateSubChunkPayload(p)) return {};
    format::ByteBuffer buf;
    buf.writeBool(false);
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
    for (int i = 0; i < 3; ++i) buf.writeByte(0);
    bool const data = !p.serializedBytes.empty();
    buf.writeByte(data ? 1 : 6); // Success / SuccessAllAir
    if (cereal) buf.writeBool(data);
    if (data || !cereal) buf.writeUnsignedVarInt(static_cast<uint32_t>(p.serializedBytes.size()));
    if (data) buf.write(p.serializedBytes.data(), p.serializedBytes.size());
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

bool ChunkInjectionQueue::parse(int32_t dim, Packet& packet, Index& index) {
    auto const& data = packet.data;
    if (!protocol::isSupportedSerializationMode(data.serializationMode) || data.payload.empty()
        || data.payload.size() > kPacketLimit) return false;
    if (data.packetId == Id::FullChunkData) {
        ChunkColumnKey pos{};
        if (!readLevel({data.payload}, dim, pos)) return false;
        packet.columns.try_emplace(Column{dim, pos.x, pos.z});
        index[{dim, pos.x, pos.z}].base = data;
        return true;
    }
    if (data.packetId != Id::SubChunkPacket) return false;
    Reader header{data.payload};
    bool cached{};
    int32_t wireDim{};
    if (!header.flag(cached) || cached || !header.zigzag(wireDim) || wireDim != dim) return false;
    auto readEntries = [&](Reader r, bool legacy) {
        int32_t x{}, y{}, z{};
        uint32_t count{};
        if (legacy) {
            int32_t n{};
            if (!r.zigzag(x) || !r.zigzag(y) || !r.zigzag(z) || !r.fixed32(n) || n < 0) return false;
            count = static_cast<uint32_t>(n);
        } else if (!r.fixed32(x) || !r.fixed32(y) || !r.fixed32(z) || !r.varUInt(count)) return false;
        if (!count || count > 8192 || count > r.bytes.size() / (legacy ? 7 : 10)) return false;
        // Keep the original center, offsets and wire layout, replacing only the entry count.
        auto countBytes = legacy ? 4u : (count < 128 ? 1u : 2u);
        auto prefix = data.payload.substr(0, data.payload.size() - r.bytes.size() - countBytes);
        prefix.append("\x01\0\0\0", legacy ? 4 : 1);
        Columns columns;
        Index sections;
        for (uint32_t i = 0; i < count; ++i) {
            auto const before = r.bytes;
            uint8_t dx{}, dy{}, dz{}, result{};
            bool hasData = true, blob{};
            if (!r.byte(dx) || !r.byte(dy) || !r.byte(dz) || !r.byte(result) || result > 6
                || (!legacy && !r.flag(hasData)) || (result == 1 && !hasData) || (hasData && !r.data(result != 1))
                || !r.heightMap(legacy) || !r.heightMap(legacy) || (!legacy && (!r.flag(blob) || blob))) return false;
            auto const cx = int64_t(x) + static_cast<int8_t>(dx);
            auto const sy = int64_t(y) + static_cast<int8_t>(dy);
            auto const cz = int64_t(z) + static_cast<int8_t>(dz);
            if (!validColumn(cx, cz) || !std::in_range<int8_t>(sy)) return false;
            if (result == 1 || result == 6) {
                Column column{dim, static_cast<int32_t>(cx), static_cast<int32_t>(cz)};
                auto const section = static_cast<int8_t>(sy);
                columns[column].insert(section);
                auto bytes = prefix;
                bytes.append(before.substr(0, before.size() - r.bytes.size()));
                sections[column].sections[section] = {data.packetId, std::move(bytes), data.serializationMode};
            }
        }
        if (!r.bytes.empty() || columns.empty()) return false;
        packet.columns.swap(columns);
        for (auto& [column, source] : sections)
            for (auto& [section, entry] : source.sections) index[column].sections[section] = std::move(entry);
        return true;
    };
    return readEntries(header, false) || readEntries(header, true);
}

bool ChunkInjectionQueue::enqueue(int32_t dim, std::vector<ChunkPacket> packets, bool snapshot) {
    if (dim < 0 || (packets.empty() && !snapshot)) return false;
    std::deque<Packet> staged;
    Index index;
    for (auto& data : packets) {
        auto& packet = staged.emplace_back(Packet{std::move(data), {}});
        if (!parse(dim, packet, index)) return false;
    }
    if (snapshot) {
        // Install all column bases before processing dependent sections, preserving order within each group.
        std::stable_partition(staged.begin(), staged.end(), [](Packet const& p) {
            return p.data.packetId == Id::FullChunkData;
        });
        cancel();
        mSnapshotPending = !staged.empty();
        mPackets.swap(staged);
        mIndex.swap(index);
    } else {
        for (auto& [column, cached] : index) {
            auto& target = mIndex[column];
            if (cached.base.packetId) target.base = std::move(cached.base);
            for (auto& [y, entry] : cached.sections) target.sections[y] = std::move(entry);
        }
        for (auto& packet : staged) mPackets.push_back(std::move(packet));
    }
    return true;
}

bool ChunkInjectionQueue::invalidateReceipt(int32_t dim, int32_t x, int32_t z, int8_t y) {
    auto it = mReceipts.find({dim, x, z});
    if (it == mReceipts.end() || !it->second.erase(y)) return false;
    if (it->second.empty()) mReceipts.erase(it);
    return true;
}

bool ChunkInjectionQueue::canReload(int32_t dim, int32_t x, int32_t z, int8_t y) const {
    Column column{dim, x, z};
    auto receipt = mReceipts.find(column);
    if (receipt == mReceipts.end() || !receipt->second.contains(y)) return false;
    auto cached = mIndex.find(column);
    if (cached == mIndex.end() || !cached->second.sections.contains(y)) return false;
    auto pending = mPending.find(column);
    if (pending != mPending.end() && pending->second.contains(y)) return false;
    return std::none_of(mPackets.begin(), mPackets.end(), [&](Packet const& packet) {
        auto it = packet.columns.find(column);
        if (it == packet.columns.end()) return false;
        return it->second.contains(y) || (it->second.empty() && !mReloadingBases.contains(column));
    });
}

bool ChunkInjectionQueue::reloadMissing(int32_t dim, int32_t x, int32_t z, int8_t y, bool columnMissing) {
    if (!canReload(dim, x, z, y)) return false;
    Column column{dim, x, z};
    auto const& cached = mIndex.at(column);
    if (columnMissing && !mReloadingBases.contains(column)) {
        if (!cached.base.packetId || mPending.contains(column)) return false;
        mPackets.push_back({cached.base, {{column, {}}}});
        mReloadingBases.insert(column);
    }
    mPackets.push_back({cached.sections.at(y), {{column, {y}}}});
    // No new receipt until drain has applied the packet and notified the request manager.
    invalidateReceipt(dim, x, z, y);
    return true;
}

ChunkDrainStatus ChunkInjectionQueue::drain(
    std::optional<int64_t> deadline, bool exportSeek, int64_t now, ChunkDispatchHooks const& hooks
) {
    using Clock = std::chrono::steady_clock;
    auto const start = Clock::now();
    auto const expired = [&] {
        if (!deadline) return false;
        auto const elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
        return now >= *deadline || uint64_t(elapsed) >= uint64_t(*deadline) - uint64_t(now);
    };
    auto const generation = mGeneration;
    auto const fail = [&] {
        if (generation != mGeneration) return holdsReplay() ? Status::HoldsReplay : Status::Idle;
        cancel();
        return Status::Failed;
    };
    auto const waiting = [&] { return holdsReplay() ? Status::HoldsReplay : Status::StreamingContinue; };
    auto const ready = [&](Column column) {
        auto const [dim, x, z] = column;
        bool const loaded = hooks.isColumnReady(dim, x, z);
        if (generation != mGeneration) return false;
        if (loaded) mWaitingSince.erase(column);
        else mWaitingSince.try_emplace(column, now);
        return loaded;
    };
    try {
        if (mPackets.empty() && mPending.empty() && (mBulk || mLanding.empty())) return Status::Idle;
        for (auto const& [column, since] : mWaitingSince) {
            if (now >= since && uint64_t(now) - uint64_t(since) >= kWaitLimitNs) {
                auto const [dim, x, z] = column;
                auto const waitedMs    = (uint64_t(now) - uint64_t(since)) / 1'000'000ull;
                playback::log::error(
                    game::activeContext(),
                    "ChunkInjectionQueue: timed out waiting for column ({}, {}, {}) readiness ({}ms)",
                    dim,
                    x,
                    z,
                    waitedMs
                );
                return fail();
            }
        }
        for (auto const& [column, since] : mSubChunkBusySince) {
            if (now >= since && uint64_t(now) - uint64_t(since) >= kWaitLimitNs) {
                auto const [dim, x, z] = column;
                auto const waitedMs    = (uint64_t(now) - uint64_t(since)) / 1'000'000ull;
                playback::log::error(
                    game::activeContext(),
                    "ChunkInjectionQueue: timed out waiting for subchunk slot on ({}, {}, {}) (Busy {}ms)",
                    dim,
                    x,
                    z,
                    waitedMs
                );
                return fail();
            }
        }
        size_t budget = (exportSeek || mBulk) ? 256u
                                              : (deadline.has_value() ? std::numeric_limits<size_t>::max() : 32u);
        while (!mPackets.empty() && budget && !expired()) {
            bool const sub = mPackets.front().data.packetId == Id::SubChunkPacket;
            if (sub) {
                // Direct application is atomic across the packet's successful entries.
                bool loaded = true;
                for (auto const& [column, sections] : mPackets.front().columns) {
                    if (expired()) return waiting();
                    if (!ready(column)) {
                        if (generation != mGeneration) return fail();
                        loaded = false;
                        break;
                    }
                }
                if (!loaded || expired()) break;
            }
            // Keep payload bytes alive if the callback replaces this generation.
            auto packet = std::move(mPackets.front());
            mPackets.pop_front();
            auto const& data = packet.data;
            if (sub && hooks.applySubChunk) {
                auto const result = hooks.applySubChunk(data.payload);
                if (generation != mGeneration) return fail();
                if (result == SubChunkApplyResult::Busy) {
                    for (auto const& [column, sections] : packet.columns) mSubChunkBusySince.try_emplace(column, now);
                    mPackets.push_front(std::move(packet));
                    break;
                }
                if (result != SubChunkApplyResult::Applied) return fail();
                for (auto const& [column, sections] : packet.columns) mSubChunkBusySince.erase(column);
            } else {
                if (!hooks.dispatchPacket(data.packetId, data.payload) || generation != mGeneration) return fail();
            }
            for (auto& [column, sections] : packet.columns) mPending[column].merge(sections);
            --budget;
        }
        for (auto it = mPending.begin(); it != mPending.end() && !expired();) {
            auto const column = it->first;
            auto const [dim, x, z] = column;
            if (mSubChunkBusySince.contains(column)) {
                ++it;
                continue;
            }
            if (!ready(column)) {
                if (generation != mGeneration) return fail();
                ++it;
                continue;
            }
            for (auto sy : it->second) {
                if (expired()) return waiting();
                if (mReceipts[column].contains(sy)) continue;
                if (!hooks.notifySubChunkLoaded(dim, x, z, sy) || generation != mGeneration) return fail();
                mReceipts[column].insert(sy);
            }
            mLanding.insert(column);
            mReloadingBases.erase(column);
            it = mPending.erase(it);
        }
        for (auto it = mLanding.begin(); !mBulk && it != mLanding.end() && !expired();) {
            if (mSubChunkBusySince.contains(*it)) {
                ++it;
                continue;
            }
            auto const [dim, x, z] = *it;
            if (!hooks.markChunkDirty(dim, x, z) || generation != mGeneration) return fail();
            it = mLanding.erase(it);
        }
        if (!mPackets.empty() || !mPending.empty() || (!mBulk && !mLanding.empty())) return waiting();
        bool const snapshot = std::exchange(mSnapshotPending, false);
        return snapshot && !exportSeek && !mBulk ? Status::CompletedYieldOneTick : Status::Completed;
    } catch (...) {
        return fail();
    }
}

bool ChunkInjectionQueue::flushLanding(int32_t dim, ChunkDispatchHooks const& hooks) {
    if (dim < 0) return false;
    auto const generation = mGeneration;
    try {
        for (auto it = mLanding.begin(); it != mLanding.end();) {
            auto const [id, x, z] = *it;
            if (id != dim) {
                ++it;
                continue;
            }
            if (!hooks.markChunkDirty(id, x, z) || generation != mGeneration) {
                if (generation == mGeneration) cancel();
                return false;
            }
            it = mLanding.erase(it);
        }
        return true;
    } catch (...) {
        if (generation == mGeneration) cancel();
        return false;
    }
}

void ChunkInjectionQueue::cancel() noexcept {
    ++mGeneration;
    mPackets.clear();
    mPending.clear();
    mReceipts.clear();
    mIndex.clear();
    mReloadingBases.clear();
    mLanding.clear();
    mWaitingSince.clear();
    mSubChunkBusySince.clear();
    mSnapshotPending = false;
}

void ChunkInjectionQueue::resetWorldState() noexcept {
    cancel();
    mBulk = false;
}

} // namespace playback::core::replay
