#include "TerrainReconstruction.h"

#include "playback/core/protocol/PacketIds.h"

#include <iterator>
#include <set>
#include <utility>

namespace playback::platform::android::mc {
namespace {

namespace Id      = core::protocol::PacketIds;
using Disposition = game::TerrainCaptureDisposition;
using Column      = std::tuple<int32_t, int32_t, int32_t>;

struct Reader {
    std::string_view bytes;

    bool skip(std::size_t n) {
        if (n > bytes.size()) return false;
        bytes.remove_prefix(n);
        return true;
    }

    bool byte(uint8_t& value) {
        if (bytes.empty()) return false;
        value = static_cast<uint8_t>(bytes.front());
        return skip(1);
    }

    bool flag(bool& value) {
        uint8_t b{};
        if (!byte(b) || b > 1) return false;
        value = b != 0;
        return true;
    }

    bool varUInt(uint32_t& value) {
        value = 0;
        for (unsigned shift = 0; shift <= 28; shift += 7) {
            uint8_t b{};
            if (!byte(b) || (shift == 28 && b > 15)) return false;
            value |= uint32_t(b & 127) << shift;
            if (b < 128) return shift == 0 || b != 0;
        }
        return false;
    }

    bool zigzag(int32_t& value) {
        uint32_t u{};
        if (!varUInt(u)) return false;
        value = static_cast<int32_t>((u >> 1) ^ (0u - (u & 1u)));
        return true;
    }

    bool fixed32(int32_t& value) {
        uint32_t u{};
        for (unsigned shift = 0; shift < 32; shift += 8) {
            uint8_t b{};
            if (!byte(b)) return false;
            u |= uint32_t(b) << shift;
        }
        value = static_cast<int32_t>(u);
        return true;
    }

    bool data(bool allowEmpty) {
        uint32_t length{};
        return varUInt(length) && (allowEmpty || length != 0) && skip(length);
    }

    bool heightMap(bool legacy) {
        uint8_t type{};
        if (!byte(type) || type > 3) return false;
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

bool readLevel(Reader r, DecodedTerrainPacket& decoded) {
    auto& s = decoded.summary;
    if (!r.zigzag(s.chunkX) || !r.zigzag(s.chunkZ) || !r.zigzag(s.dimensionId) || !r.varUInt(s.subChunkCount))
        return false;
    auto body = [&](Reader in, bool cereal) {
        if (cereal) {
            bool    hasLimit{};
            int32_t limit{};
            if (!in.flag(hasLimit) || (hasLimit && !in.zigzag(limit))) return false;
        } else if (s.subChunkCount == UINT32_MAX - 1u && !in.skip(2)) return false; // LE uint16 limit
        if (!in.flag(s.cacheEnabled)) return false;
        if (cereal || s.cacheEnabled) {
            uint32_t hashes{};
            if (!in.varUInt(hashes) || s.cacheEnabled != (hashes != 0) || hashes > in.bytes.size() / 8
                || !in.skip(std::size_t(hashes) * 8))
                return false;
        }
        if (!in.data(s.cacheEnabled)) return false;
        bool biomeUpdate{};
        return in.bytes.empty() || (cereal && in.flag(biomeUpdate) && in.bytes.empty());
    };
    // Native cereal versions encode a separate optional limit and an unconditional hash vector.
    if (!body(r, false) && (s.subChunkCount >= UINT32_MAX - 1u || !body(r, true))) return false;
    decoded.columns.emplace(s.dimensionId, s.chunkX, s.chunkZ);
    return true;
}

bool readSub(Reader r, DecodedTerrainPacket& decoded, bool legacy) {
    auto&   s = decoded.summary;
    int32_t y{};
    if (!r.flag(s.cacheEnabled) || !r.zigzag(s.dimensionId)) return false;
    if (legacy) {
        int32_t count{};
        if (!r.zigzag(s.chunkX) || !r.zigzag(y) || !r.zigzag(s.chunkZ) || !r.fixed32(count) || count < 0) return false;
        s.subChunkCount = static_cast<uint32_t>(count);
    } else if (!r.fixed32(s.chunkX) || !r.fixed32(y) || !r.fixed32(s.chunkZ) || !r.varUInt(s.subChunkCount)) {
        return false;
    }
    if (!s.subChunkCount || s.subChunkCount > 8192 || s.subChunkCount > r.bytes.size() / (legacy ? 6 : 10))
        return false;
    bool anyBlob{};
    for (uint32_t i = 0; i < s.subChunkCount; ++i) {
        uint8_t dx{}, dy{}, dz{}, result{};
        if (!r.byte(dx) || !r.byte(dy) || !r.byte(dz) || !r.byte(result) || result > 6) return false;
        bool hasData = !s.cacheEnabled || result != 6; // Legacy cached SuccessAllAir omits the string.
        bool hasBlob = s.cacheEnabled;
        if ((!legacy && !r.flag(hasData)) || (hasData && !r.data(s.cacheEnabled || result != 1)) || !r.heightMap(legacy)
            || !r.heightMap(legacy) || (!legacy && !r.flag(hasBlob)) || (hasBlob && (!s.cacheEnabled || !r.skip(8))))
            return false;
        if (result == 1 && !(s.cacheEnabled ? hasBlob : hasData)) return false;
        if (result != 1 && result != 6) decoded.complete = false;
        anyBlob       |= hasBlob;
        auto const x   = int64_t(s.chunkX) + static_cast<int8_t>(dx);
        auto const sy  = int64_t(y) + static_cast<int8_t>(dy);
        auto const z   = int64_t(s.chunkZ) + static_cast<int8_t>(dz);
        if (!std::in_range<int32_t>(x) || !std::in_range<int32_t>(z) || !std::in_range<int32_t>(sy)) return false;
        decoded.columns.emplace(s.dimensionId, static_cast<int32_t>(x), static_cast<int32_t>(z));
        if (result == 1 || result == 6)
            decoded.sections.emplace_back(static_cast<int32_t>(x), static_cast<int32_t>(sy), static_cast<int32_t>(z));
    }
    return r.bytes.empty() && anyBlob == s.cacheEnabled;
}

} // namespace

std::optional<DecodedTerrainPacket> decodeTerrainPacket(uint16_t id, std::string_view payload) {
    DecodedTerrainPacket decoded{};
    if (id == Id::FullChunkData) {
        if (!readLevel({payload}, decoded)) return std::nullopt;
    } else if (id == Id::SubChunkPacket) {
        if (!readSub({payload}, decoded, false)) {
            decoded = {};
            if (!readSub({payload}, decoded, true)) return std::nullopt;
        }
    } else return std::nullopt;
    decoded.summary.packetId = id;
    return decoded;
}

namespace {
bool reconstruct(Column const& column, TerrainReconstructCallbacks const& cb, game::TerrainCaptureOutput& out) {
    auto const [dim, x, z] = column;
    auto valid             = [&](game::SerializedPacketData const& pkt, uint16_t expected) {
        if (pkt.packetId != expected) return false;
        auto const d = decodeTerrainPacket(expected, pkt.payload);
        return d && d->complete && !d->summary.cacheEnabled && d->columns.size() == 1 && d->columns.contains(column);
    };
    if (!cb.isChunkResident || !cb.serializeLevelChunk || !cb.serializeSubChunks) return false;
    std::optional<game::SerializedPacketData> level;
    std::vector<game::SerializedPacketData>   subs;
    try {
        if (!cb.isChunkResident(dim, x, z)) return false;
        level = cb.serializeLevelChunk(dim, x, z);
        if (!level || !valid(*level, Id::FullChunkData)) return false;
        subs = cb.serializeSubChunks(dim, x, z);
        if (subs.empty()) return false;
        for (auto const& pkt : subs) {
            if (!valid(pkt, Id::SubChunkPacket)) return false;
        }
    } catch (...) {
        return false;
    }
    out.packets.push_back(std::move(*level));
    out.packets.insert(out.packets.end(), std::make_move_iterator(subs.begin()), std::make_move_iterator(subs.end()));
    return true;
}

} // namespace

std::optional<DecodedColumnSummary> extractDecodedColumnSummary(game::SerializedPacketData const& pkt) {
    auto decoded = decodeTerrainPacket(pkt.packetId, pkt.payload);
    if (!decoded) return std::nullopt;
    auto& hash = decoded->summary.payloadHash;
    hash       = 14695981039346656037ULL;
    for (char b : pkt.payload) hash = (hash ^ static_cast<uint8_t>(b)) * 1099511628211ULL;
    return decoded->summary;
}

game::TerrainCaptureOutput TerrainReconstruction::handleTerrainCapturePacket(
    uint16_t         packetId,
    std::string_view payload,
    TerrainReconstructCallbacks const&
) {
    mFailure.clear();
    if (packetId != Id::FullChunkData && packetId != Id::SubChunkPacket) return {};
    auto const decoded = decodeTerrainPacket(packetId, payload);
    if (!decoded) {
        mFailure = "Malformed terrain packet " + std::to_string(packetId);
        return {Disposition::Failed, {}, {}};
    }
    if (!decoded->summary.cacheEnabled) return {};
    auto& queue = mTarget == decoded->summary.dimensionId ? mStaged : mPending;
    for (auto const& key : decoded->columns) queue.try_emplace(key, 0);
    return {Disposition::DeferredForReconstruction, {}, {}};
}

game::TerrainCaptureOutput
TerrainReconstruction::drainReconstructed(int32_t activeDimensionId, TerrainReconstructCallbacks const& callbacks) {
    mFailure.clear();
    game::TerrainCaptureOutput out;
    for (auto it = mPending.begin(); it != mPending.end();) {
        auto const& [dim, x, z] = it->first;
        if (dim != activeDimensionId || mTarget == dim) {
            ++it;
            continue;
        }
        if (!reconstruct(it->first, callbacks, out)) {
            if (++it->second < kMaxDeferRetries) {
                out.disposition = Disposition::DeferredForReconstruction;
                ++it;
                continue;
            }
            mFailure = "Terrain reconstruction retries exhausted: dimension " + std::to_string(dim) + " column ("
                     + std::to_string(x) + ", " + std::to_string(z) + ")";
        }
        it = mPending.erase(it);
    }
    if (!mFailure.empty()) out.disposition = Disposition::Failed;
    else if (!out.packets.empty()) out.disposition = Disposition::ReconstructedImmediate;
    return out;
}

void TerrainReconstruction::stageDimensionTransition(int32_t targetDim) {
    if (mTarget != targetDim) mStaged.clear();
    mTarget = targetDim;
}

void TerrainReconstruction::commitDimensionTransition(int32_t confirmedDim) {
    std::erase_if(mPending, [confirmedDim](auto const& entry) { return std::get<0>(entry.first) != confirmedDim; });
    if (mTarget == confirmedDim) mPending.merge(mStaged);
    abortDimensionStaging();
}

void TerrainReconstruction::abortDimensionStaging() {
    mTarget.reset();
    mStaged.clear();
}

void TerrainReconstruction::clear() {
    abortDimensionStaging();
    mPending.clear();
    mFailure.clear();
}

} // namespace playback::platform::android::mc
