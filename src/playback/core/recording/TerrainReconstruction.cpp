#include "TerrainReconstruction.h"

#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"

#include <iterator>
#include <set>
#include <utility>

namespace playback::core::recording {
namespace {

namespace Id      = core::protocol::PacketIds;
using Disposition = TerrainCaptureDisposition;
using Column      = std::tuple<int32_t, int32_t, int32_t>;

} // namespace

std::optional<DecodedTerrainPacket> decodeTerrainPacket(uint16_t id, std::string_view payload) {
    DecodedTerrainPacket decoded{};
    if (id == Id::FullChunkData) {
        auto p = protocol::parseLevelChunkPacket(payload);
        if (!p) return {};
        decoded.summary = {id, p->dimensionId, p->chunkX, p->chunkZ, p->subChunkCount, p->cacheEnabled};
        decoded.columns.emplace(p->dimensionId, p->chunkX, p->chunkZ);
    } else if (id == Id::SubChunkPacket) {
        auto p = protocol::parseSubChunkPacket(payload);
        if (!p) return {};
        decoded.summary =
            {id, p->dimensionId, p->originX, p->originZ, static_cast<uint32_t>(p->entries.size()), p->cacheEnabled};
        for (auto const& e : p->entries) {
            auto x = p->originX + e.dx, z = p->originZ + e.dz;
            decoded.columns.emplace(p->dimensionId, x, z);
            if (e.result == 1 || e.result == 6) decoded.sections.emplace_back(x, p->originY + e.dy, z);
            else decoded.complete = false;
        }
    } else return std::nullopt;
    return decoded;
}

bool SerializedColumn::validFor(int32_t dim, int32_t x, int32_t z) const {
    Column column{dim, x, z};
    auto   valid = [&](format::SerializedPacket const& pkt, uint16_t expected) {
        if (pkt.packetId != expected) return false;
        auto const d = decodeTerrainPacket(expected, pkt.payload);
        return d && d->complete && !d->summary.cacheEnabled && d->columns.size() == 1 && d->columns.contains(column);
    };
    if (!valid(level, Id::FullChunkData) || subs.empty()) return false;
    for (auto const& pkt : subs)
        if (!valid(pkt, Id::SubChunkPacket)) return false;
    return true;
}

namespace {
enum class Capture { Ready, Missing, Corrupt };
Capture reconstruct(Column const& column, TerrainReconstructCallbacks const& cb, TerrainCaptureOutput& out) {
    auto const [dim, x, z] = column;
    if (!cb.readColumnState || !cb.serializeColumn) return Capture::Corrupt;
    std::optional<SerializedColumn> result;
    try {
        if (!cb.readColumnState(dim, x, z).ready()) return Capture::Missing;
        result = cb.serializeColumn(dim, x, z);
        if (!result || result->subs.empty()) return Capture::Missing;
        if (!result->validFor(dim, x, z)) return Capture::Corrupt;
    } catch (...) {
        return Capture::Corrupt;
    }
    out.packets.push_back(std::move(result->level));
    auto& subs = result->subs;
    out.packets.insert(out.packets.end(), std::make_move_iterator(subs.begin()), std::make_move_iterator(subs.end()));
    if (!result->persistentChunk.empty()) out.persistentChunks.push_back(std::move(result->persistentChunk));
    return Capture::Ready;
}

} // namespace

std::optional<DecodedColumnSummary> extractDecodedColumnSummary(format::SerializedPacket const& pkt) {
    auto decoded = decodeTerrainPacket(pkt.packetId, pkt.payload);
    if (!decoded) return std::nullopt;
    auto& hash = decoded->summary.payloadHash;
    hash       = 14695981039346656037ULL;
    for (char b : pkt.payload) hash = (hash ^ static_cast<uint8_t>(b)) * 1099511628211ULL;
    return decoded->summary;
}

TerrainCaptureOutput TerrainReconstruction::handleTerrainCapturePacket(uint16_t packetId, std::string_view payload) {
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

TerrainCaptureOutput TerrainReconstruction::drainReconstructed(
    int32_t                             activeDimensionId,
    TerrainReconstructCallbacks const&  callbacks,
    bool                                finish,
    std::chrono::steady_clock::duration timeBudget,
    std::size_t                         maxReconstructedPerTick,
    std::size_t                         maxInspectedPerTick
) {
    auto const deadline = std::chrono::steady_clock::now() + timeBudget;
    mFailure.clear();
    TerrainCaptureOutput out;
    if (mDrainCursor && std::get<0>(*mDrainCursor) != activeDimensionId) mDrainCursor.reset();
    if (mTarget == activeDimensionId) return out;

    // The dimension prefix lets us skip inactive queues even when they are large.
    Key const first{activeDimensionId, INT32_MIN, INT32_MIN};
    auto const anchor = mDrainCursor.value_or(first);
    mDrainCursor.reset();
    auto        it            = mPending.lower_bound(anchor);
    bool        wrapped       = false;
    std::size_t inspected     = 0;
    std::size_t reconstructed = 0;
    for (;;) {
        if (it == mPending.end() || std::get<0>(it->first) != activeDimensionId) {
            if (wrapped || anchor == first) break;
            wrapped = true;
            it      = mPending.lower_bound(first);
            continue;
        }
        // Compare keys because the starting column may already have been erased.
        if (wrapped && it->first >= anchor) break;
        if (!finish && inspected > 0
            && ((reconstructed > 0 && reconstructed >= maxReconstructedPerTick) || inspected >= maxInspectedPerTick
                || std::chrono::steady_clock::now() >= deadline)) {
            mDrainCursor    = it->first;
            out.disposition = Disposition::DeferredForReconstruction;
            break;
        }
        ++inspected;
        auto const& [dim, x, z] = it->first;
        auto status = reconstruct(it->first, callbacks, out);
        if (status == Capture::Ready) {
            ++reconstructed;
        } else {
            if (status == Capture::Missing && ++it->second < kMaxDeferRetries) {
                out.disposition = Disposition::DeferredForReconstruction;
                ++it;
                continue;
            }
            mFailure = status == Capture::Missing ? "Terrain reconstruction retries exhausted"
                                                  : "Corrupt terrain serialization";
            mFailure +=
                ": dimension " + std::to_string(dim) + " column (" + std::to_string(x) + ", " + std::to_string(z) + ")";
        }
        it = mPending.erase(it);
    }
    if (!mFailure.empty()) out.disposition = Disposition::Failed;
    else if (!out.packets.empty()) out.disposition = Disposition::ReconstructedImmediate;
    return out;
}

void TerrainReconstruction::stageDimensionTransition(int32_t targetDim) {
    mDrainCursor.reset();
    if (mTarget != targetDim) mStaged.clear();
    mTarget = targetDim;
}

void TerrainReconstruction::commitDimensionTransition(int32_t confirmedDim) {
    std::erase_if(mPending, [confirmedDim](auto const& entry) { return std::get<0>(entry.first) != confirmedDim; });
    if (mTarget == confirmedDim) mPending.merge(mStaged);
    abortDimensionStaging();
}

void TerrainReconstruction::abortDimensionStaging() {
    mDrainCursor.reset();
    mTarget.reset();
    mStaged.clear();
}

void TerrainReconstruction::clear() {
    abortDimensionStaging();
    mPending.clear();
    mFailure.clear();
}

} // namespace playback::core::recording
