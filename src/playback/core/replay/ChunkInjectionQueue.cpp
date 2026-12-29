#include "playback/core/replay/ChunkInjectionQueue.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <utility>

namespace playback::core::replay {
namespace {
namespace Id = protocol::PacketIds;
using Status = ChunkDrainStatus;
constexpr size_t kPacketLimit = 32u * 1024u * 1024u;
constexpr uint64_t kWaitLimitNs = 30'000'000'000ull;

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

struct ColumnHasher {
    uint64_t h1 = 14695981039346656037ull; // FNV-1a 64-bit offset basis.
    uint64_t h2 = 0x9e3779b97f4a7c15ull;   // SplitMix64 seed.

    static uint64_t splitmix64(uint64_t x) noexcept {
        x += 0x9e3779b97f4a7c15ull;
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
        return x ^ (x >> 31);
    }

    void mixU64(uint64_t value) noexcept {
        for (int i = 0; i < 8; ++i) {
            h1 ^= (value >> (i * 8)) & 0xffu;
            h1 *= 1099511628211ull;
        }
        h2 = splitmix64(h2 ^ value);
    }

    void mixBytes(std::string_view bytes) noexcept {
        mixU64(bytes.size());
        for (unsigned char c : bytes) {
            h1 ^= c;
            h1 *= 1099511628211ull;
        }
        size_t i = 0;
        for (; i + 8 <= bytes.size(); i += 8) {
            uint64_t word = 0;
            std::memcpy(&word, bytes.data() + i, 8);
            h2 = splitmix64(h2 ^ word);
        }
        if (i < bytes.size()) {
            uint64_t tail = 0;
            std::memcpy(&tail, bytes.data() + i, bytes.size() - i);
            h2 = splitmix64(h2 ^ tail);
        }
    }

    void mixPacket(ChunkPacket const& pkt) noexcept {
        mixU64(pkt.packetId);
        mixU64(pkt.serializationMode.has_value() ? 1u : 0u);
        mixU64(pkt.serializationMode.value_or(0u));
        mixBytes(pkt.payload);
    }
};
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

ChunkInjectionQueue::ColumnSignature
ChunkInjectionQueue::computeColumnSignature(Column const& column, CachedColumn const& cached) noexcept {
    ColumnHasher hasher;
    auto const [dim, x, z] = column;
    hasher.mixU64(static_cast<uint64_t>(static_cast<uint32_t>(dim)));
    hasher.mixU64(static_cast<uint64_t>(static_cast<uint32_t>(x)));
    hasher.mixU64(static_cast<uint64_t>(static_cast<uint32_t>(z)));

    uint64_t totalBytes  = 0;
    uint64_t packetCount = 0;
    hasher.mixU64(cached.base.packetId ? 1u : 0u);
    if (cached.base.packetId) {
        hasher.mixPacket(cached.base);
        totalBytes += cached.base.payload.size();
        ++packetCount;
    }
    hasher.mixU64(cached.sections.size());
    for (auto const& [y, sectionPacket] : cached.sections) {
        hasher.mixU64(static_cast<uint64_t>(static_cast<uint8_t>(y)));
        hasher.mixPacket(sectionPacket);
        totalBytes += sectionPacket.payload.size();
        ++packetCount;
    }
    return {hasher.h1, hasher.h2, totalBytes, packetCount};
}

void ChunkInjectionQueue::promoteAppliedColumns() {
    if (mPendingSignatures.empty()) return;
    std::set<Column> stillQueued;
    for (auto const& packet : mPackets) {
        for (auto const& [column, _] : packet.columns) stillQueued.insert(column);
    }
    for (auto it = mPendingSignatures.begin(); it != mPendingSignatures.end();) {
        auto const& column = it->first;
        if (stillQueued.contains(column) || mPending.contains(column) || mLanding.contains(column)
            || mWaitingSince.contains(column) || mSubChunkBusySince.contains(column)
            || mReloadingBases.contains(column) || mDirtyColumns.contains(column)) {
            ++it;
            continue;
        }
        auto cachedIt = mIndex.find(column);
        if (cachedIt == mIndex.end() || !cachedIt->second.base.packetId) {
            it = mPendingSignatures.erase(it);
            continue;
        }
        bool allNotified = true;
        if (!cachedIt->second.sections.empty()) {
            auto receiptIt = mReceipts.find(column);
            if (receiptIt == mReceipts.end()) {
                allNotified = false;
            } else {
                for (auto const& [y, _] : cachedIt->second.sections) {
                    if (!receiptIt->second.contains(y)) {
                        allNotified = false;
                        break;
                    }
                }
            }
        }
        if (allNotified) {
            mAppliedSignatures.insert_or_assign(column, it->second);
            it = mPendingSignatures.erase(it);
        } else {
            ++it;
        }
    }
}

bool ChunkInjectionQueue::enqueue(
    int32_t                     dim,
    std::vector<ChunkPacket>    packets,
    bool                        snapshot,
    ColumnResidencyCheck const& isColumnResident
) {
    if (dim < 0 || (packets.empty() && !snapshot)) return false;
    std::deque<Packet> staged;
    Index index;
    for (auto& data : packets) {
        auto& packet = staged.emplace_back(Packet{std::move(data), {}});
        if (!parse(dim, packet, index)) return false;
    }
    if (snapshot) {
        // Cross-dimension snapshots must never reuse columns from a previous dimension.
        if (mActiveDimension.has_value() && *mActiveDimension != dim) {
            cancel();
        }
        std::set<Column>                  reusedColumns;
        std::map<Column, ColumnSignature> incomingPendingSignatures;
        for (auto const& [column, cached] : index) {
            if (!cached.base.packetId) continue;
            auto const sig       = computeColumnSignature(column, cached);
            auto const appliedIt = mAppliedSignatures.find(column);
            bool       reusable  = appliedIt != mAppliedSignatures.end() && appliedIt->second == sig
                && !mDirtyColumns.contains(column) && !mPending.contains(column) && !mLanding.contains(column)
                && !mWaitingSince.contains(column) && !mSubChunkBusySince.contains(column)
                && !mReloadingBases.contains(column);
            if (reusable && !cached.sections.empty()) {
                auto const receiptIt = mReceipts.find(column);
                if (receiptIt == mReceipts.end()) {
                    reusable = false;
                } else {
                    for (auto const& [y, _] : cached.sections) {
                        if (!receiptIt->second.contains(y)) {
                            reusable = false;
                            break;
                        }
                    }
                }
            }
            if (reusable && isColumnResident) {
                auto const [colDim, colX, colZ] = column;
                reusable                        = isColumnResident(colDim, colX, colZ);
            }
            if (reusable) reusedColumns.insert(column);
            else incomingPendingSignatures.insert_or_assign(column, sig);
        }

        // Install all column bases before dependent sections, preserving order within each group.
        std::deque<Packet>                  bases;
        std::deque<Packet>                  sections;
        std::set<std::pair<Column, int8_t>> emittedSplitSections;
        for (auto& packet : staged) {
            if (packet.data.packetId == Id::FullChunkData) {
                auto const& column = packet.columns.begin()->first;
                if (!reusedColumns.contains(column)) bases.push_back(std::move(packet));
                continue;
            }
            bool anyReused = false;
            bool anyNeeded = false;
            for (auto const& [column, _] : packet.columns) {
                if (reusedColumns.contains(column)) anyReused = true;
                else anyNeeded = true;
            }
            if (!anyNeeded) continue;
            if (!anyReused) {
                sections.push_back(std::move(packet));
                continue;
            }
            // Mixed multi-column SubChunkPacket: emit only single-entry packets for non-reused columns.
            for (auto const& [column, ys] : packet.columns) {
                if (reusedColumns.contains(column)) continue;
                auto const& cachedSections = index.at(column).sections;
                for (auto y : ys) {
                    if (!emittedSplitSections.emplace(column, y).second) continue;
                    sections.push_back({cachedSections.at(y), {{column, {y}}}});
                }
            }
        }

        for (auto it = mIndex.begin(); it != mIndex.end();) {
            if (reusedColumns.contains(it->first)) ++it;
            else it = mIndex.erase(it);
        }
        for (auto it = mReceipts.begin(); it != mReceipts.end();) {
            if (reusedColumns.contains(it->first)) ++it;
            else it = mReceipts.erase(it);
        }
        for (auto it = mAppliedSignatures.begin(); it != mAppliedSignatures.end();) {
            if (reusedColumns.contains(it->first)) ++it;
            else it = mAppliedSignatures.erase(it);
        }
        ++mGeneration;
        mPackets.clear();
        mPending.clear();
        mPendingSignatures.clear();
        mReloadingBases.clear();
        mLanding.clear();
        mWaitingSince.clear();
        mSubChunkBusySince.clear();
        mDirtyColumns.clear();
        for (auto& [column, cached] : index) {
            if (!reusedColumns.contains(column)) mIndex[column] = std::move(cached);
        }
        mPendingSignatures = std::move(incomingPendingSignatures);
        for (auto& packet : bases) mPackets.push_back(std::move(packet));
        for (auto& packet : sections) mPackets.push_back(std::move(packet));
        mActiveDimension = dim;
        mSnapshotPending = !mPackets.empty();
    } else {
        if (mActiveDimension.has_value() && *mActiveDimension != dim) {
            cancel();
        }
        mActiveDimension = dim;
        for (auto& [column, cached] : index) {
            mAppliedSignatures.erase(column);
            mPendingSignatures.erase(column);
            auto& target = mIndex[column];
            if (cached.base.packetId) target.base = std::move(cached.base);
            for (auto& [y, entry] : cached.sections) target.sections[y] = std::move(entry);
        }
        for (auto& packet : staged) {
            packet.streaming = true;
            for (auto const& [column, sections] : packet.columns) invalidateStreamingReceipts(column, sections);
            mPackets.push_back(std::move(packet));
        }
    }
    return true;
}

void ChunkInjectionQueue::invalidateStreamingReceipts(Column const& column, std::set<int8_t> const& sections) {
    auto it = mReceipts.find(column);
    if (it == mReceipts.end()) return;
    // A base packet has no section coordinates and supersedes the entire column.
    for (auto y : sections) it->second.erase(y);
    if (sections.empty() || it->second.empty()) mReceipts.erase(it);
}

void ChunkInjectionQueue::invalidateColumn(int32_t dim, int32_t x, int32_t z) {
    if (dim < 0) return;
    Column const column{dim, x, z};
    mAppliedSignatures.erase(column);
    mPendingSignatures.erase(column);
    mDirtyColumns.insert(column);
}

void ChunkInjectionQueue::invalidateDimension(int32_t dim) noexcept {
    if (dim < 0) return;
    std::erase_if(mAppliedSignatures, [dim](auto const& entry) { return std::get<0>(entry.first) == dim; });
    std::erase_if(mPendingSignatures, [dim](auto const& entry) { return std::get<0>(entry.first) == dim; });
}

bool ChunkInjectionQueue::invalidateReceipt(int32_t dim, int32_t x, int32_t z, int8_t y) {
    Column column{dim, x, z};
    mAppliedSignatures.erase(column);
    mPendingSignatures.erase(column);
    auto it = mReceipts.find(column);
    if (it == mReceipts.end() || !it->second.erase(y)) return false;
    if (it->second.empty()) mReceipts.erase(it);
    return true;
}

bool ChunkInjectionQueue::canReload(int32_t dim, int32_t x, int32_t z, int8_t y, bool allowUnreceipted) const {
    Column column{dim, x, z};
    if (mSubChunkBusySince.contains(column)) return false;
    if (!allowUnreceipted) {
        auto receipt = mReceipts.find(column);
        if (receipt == mReceipts.end() || !receipt->second.contains(y)) return false;
    }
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

bool ChunkInjectionQueue::reloadMissing(
    int32_t dim, int32_t x, int32_t z, int8_t y, bool columnMissing, bool allowUnreceipted
) {
    if (!canReload(dim, x, z, y, allowUnreceipted)) return false;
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
        for (auto it = mWaitingSince.begin(); it != mWaitingSince.end();) {
            auto const& [column, since] = *it;
            if (now >= since && uint64_t(now) - uint64_t(since) >= kWaitLimitNs) {
                auto const [dim, x, z] = column;
                bool const loaded = hooks.isColumnReady(dim, x, z);
                if (generation != mGeneration) return fail();
                if (loaded) {
                    it = mWaitingSince.erase(it);
                    continue;
                }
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
            ++it;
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
            for (auto& [column, sections] : packet.columns) {
                auto& pending = mPending[column];
                if (packet.streaming) {
                    // An older packet may have been notified since enqueue (budget limit or Busy retry).
                    invalidateStreamingReceipts(column, sections);
                    if (!sub) pending.clear();
                }
                pending.merge(sections);
            }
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
        promoteAppliedColumns();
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
        promoteAppliedColumns();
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
    mAppliedSignatures.clear();
    mPendingSignatures.clear();
    mDirtyColumns.clear();
    mActiveDimension.reset();
    mSnapshotPending = false;
}

void ChunkInjectionQueue::cancelPendingForSnapshot() noexcept {
    ++mGeneration;
    auto const invalidate = [this](Column const& column) noexcept {
        mAppliedSignatures.erase(column);
        mReceipts.erase(column);
        mIndex.erase(column);
    };
    for (auto const& packet : mPackets) {
        for (auto const& [column, _] : packet.columns) invalidate(column);
    }
    for (auto const& [column, _] : mPending) invalidate(column);
    for (auto const& column : mLanding) invalidate(column);
    for (auto const& [column, _] : mWaitingSince) invalidate(column);
    for (auto const& [column, _] : mSubChunkBusySince) invalidate(column);
    for (auto const& column : mReloadingBases) invalidate(column);
    for (auto const& [column, _] : mPendingSignatures) invalidate(column);
    for (auto const& column : mDirtyColumns) invalidate(column);

    for (auto it = mAppliedSignatures.begin(); it != mAppliedSignatures.end();) {
        auto const& column = it->first;
        auto const  cached = mIndex.find(column);
        bool        valid  = cached != mIndex.end() && cached->second.base.packetId != 0;
        if (valid && !cached->second.sections.empty()) {
            auto const receipt = mReceipts.find(column);
            if (receipt == mReceipts.end()) {
                valid = false;
            } else {
                for (auto const& [y, _] : cached->second.sections) {
                    if (!receipt->second.contains(y)) {
                        valid = false;
                        break;
                    }
                }
            }
        }
        if (valid) {
            ++it;
        } else {
            mReceipts.erase(column);
            mIndex.erase(column);
            it = mAppliedSignatures.erase(it);
        }
    }

    mPackets.clear();
    mPending.clear();
    mReloadingBases.clear();
    mLanding.clear();
    mWaitingSince.clear();
    mSubChunkBusySince.clear();
    mPendingSignatures.clear();
    mSnapshotPending = false;
}

void ChunkInjectionQueue::resetWorldState() noexcept {
    cancel();
    mBulk = false;
}

} // namespace playback::core::replay
