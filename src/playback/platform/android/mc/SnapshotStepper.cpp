#include "playback/platform/android/mc/SnapshotStepper.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <set>

namespace playback::platform::android::mc {
namespace {
namespace ids = core::protocol::PacketIds;
using Status  = game::WorldSnapshotStatus;

game::WorldSnapshotStepResult outcome(Status status, std::string reason = {}) {
    game::WorldSnapshotStepResult result;
    result.status = status;
    result.error  = std::move(reason);
    return result;
}

int32_t chunkCoord(double block) { return static_cast<int32_t>(std::floor(block / 16.0)); }
} // namespace

void SnapshotStepper::invalidateCache() {
    mCommitted.clear();
    mAwaitingCommit.reset();
    mJob.reset();
}

void SnapshotStepper::onSessionChanged(uint64_t id) {
    if (mWorldSession != id) invalidateCache();
    mWorldSession = id;
}

void SnapshotStepper::onDimensionChanged(int32_t id) {
    if (mDimension != id) invalidateCache();
    mDimension = id;
}

void SnapshotStepper::selectWorld(Request const& request) {
    onDimensionChanged(request.dimensionId);
    if (mRecording != request.session) invalidateCache();
    mRecording = request.session;
}

void SnapshotStepper::markColumnDirty(int32_t dim, int32_t x, int32_t z) {
    if (dim != mDimension) return;
    mCommitted.erase({x, z});
    if (mJob) mJob->staged.erase({x, z});
    if (mAwaitingCommit) mAwaitingCommit->erase({x, z});
}

void SnapshotStepper::markColumnsDirtyFromPacket(uint16_t id, std::string_view payload, int32_t dim) {
    if (id != ids::FullChunkData && id != ids::SubChunkPacket && id != ids::UpdateBlock && id != ids::UpdateBlockSynced
        && id != ids::BlockActorData && id != ids::UpdateSubChunkBlocks)
        return;

    core::format::ByteBuffer buf(payload);
    if (id == ids::FullChunkData) {
        auto x = buf.getVarInt();
        auto z = buf.getVarInt();
        auto d = buf.getVarInt();
        if (x && z && d) return markColumnDirty(d.value(), x.value(), z.value());
    } else if (id != ids::SubChunkPacket) {
        auto x = buf.getVarInt();
        auto y = buf.getUnsignedVarInt();
        auto z = buf.getVarInt();
        if (x && y && z) {
            if (id == ids::UpdateSubChunkBlocks) return markColumnDirty(dim, x.value(), z.value());
            return markColumnDirty(dim, chunkCoord(x.value()), chunkCoord(z.value()));
        }
    } else if (buf.getByte()) {
        auto d = buf.getVarInt();
        if (d) dim = d.value();
    }
    // A SubChunk response can span multiple columns. Its entry layout varies with the codec.
    // Also handle truncated terrain packets conservatively without cancelling the active job.
    if (dim != mDimension) return;
    mCommitted.clear();
    if (mJob) mJob->staged.clear();
    if (mAwaitingCommit) mAwaitingCommit->clear();
}

void SnapshotStepper::notifyCommitted(Result const& snapshot) {
    if (snapshot.status != Status::Ready || snapshot.dimensionId != mDimension || !mAwaitingCommit) return;
    mCommitted = std::move(*mAwaitingCommit);
    mAwaitingCommit.reset();
}

bool SnapshotStepper::beginRotation(Request const& request) {
    selectWorld(request);
    mAwaitingCommit.reset();
    mJob           = Job{};
    mJob->rotation = true;
    return true;
}

void SnapshotStepper::discardRotation() {
    mJob.reset();
    mAwaitingCommit.reset();
}

SnapshotStepper::Result SnapshotStepper::stepInitial(Request const& request, SnapshotCaptureCallbacks const& cb) {
    selectWorld(request);
    if (!mJob || mJob->rotation) {
        mAwaitingCommit.reset();
        mJob = Job{};
    }
    return step(request, request.finishNow, cb);
}

SnapshotStepper::Result
SnapshotStepper::stepRotation(Request const& request, bool finalPass, SnapshotCaptureCallbacks const& cb) {
    if (!mJob || !mJob->rotation || request.session != mRecording || request.dimensionId != mDimension) {
        if (mJob && mJob->rotation) invalidateCache();
        return outcome(Status::Failed, "Snapshot rotation is inactive or its session/dimension changed");
    }
    return step(request, finalPass || request.finishNow, cb);
}

SnapshotStepper::Result
SnapshotStepper::step(Request const& request, bool finish, SnapshotCaptureCallbacks const& cb) try {
    auto fail = [&](std::string reason) {
        mJob.reset();
        return outcome(Status::Failed, std::move(reason));
    };
    if (!cb.isWorldReady || !cb.readLivePose) return fail("Missing world readiness or pose callback");
    if (!cb.isWorldReady()) return outcome(Status::NotReady, "World is not ready");
    auto pose = cb.readLivePose();
    if (!pose || !pose->valid || !pose->hasPosition || !std::isfinite(pose->y) || !std::isfinite(pose->yaw)
        || !std::isfinite(pose->pitch) || !(std::abs(pose->x) <= 30000016.f && std::abs(pose->z) <= 30000016.f))
        return outcome(Status::NotReady, "Live player pose is not ready");
    if (!cb.enumerateColumns || !cb.readDimensionRange) return fail("Missing chunk enumeration or dimension callback");
    if (!cb.captureLocalPlayer) return fail("Missing local player callback");
    if (!cb.collectConfigPackets || !cb.captureActorSpawns) return fail("Missing configuration or actor callback");

    auto&      job       = *mJob;
    auto const dim       = request.dimensionId;
    auto       enumerate = [&] {
        auto          columns = cb.enumerateColumns(dim, chunkCoord(pose->x), chunkCoord(pose->z));
        std::set<Key> seen;
        std::erase_if(columns, [&](Key key) { return !seen.insert(key).second; });
        return columns;
    };
    bool const first = !job.started;
    if (first) {
        job.columns = enumerate();
        job.started = true;
    }
    auto capture = [&](Key key) -> std::string {
        if (job.staged.contains(key)) return {};
        if (auto it = mCommitted.find(key); it != mCommitted.end()) {
            job.staged.emplace(key, it->second);
            return {};
        }
        auto const [x, z] = key;
        auto diagnostic   = [&](std::string stage) {
            return stage + " at chunk (" + std::to_string(x) + ", " + std::to_string(z) + ")";
        };
        if (!cb.serializeLevelChunk || !cb.serializeSubChunks)
            return diagnostic("Missing chunk serialization callback");
        auto level = cb.serializeLevelChunk(dim, x, z);
        if (!level || level->packetId != ids::FullChunkData || level->payload.empty())
            return diagnostic("Invalid LevelChunk serialization");
        auto subs = cb.serializeSubChunks(dim, x, z);
        if (subs.empty() || std::any_of(subs.begin(), subs.end(), [](auto const& p) {
                return p.packetId != ids::SubChunkPacket || p.payload.empty();
            }))
            return diagnostic("Invalid SubChunk serialization");
        job.staged.emplace(key, std::make_shared<Column>(Column{std::move(*level), std::move(subs)}));
        return {};
    };

    constexpr size_t columnsPerTick = 8;
    if (!finish) {
        auto const end = (std::min)(job.next + columnsPerTick, job.columns.size());
        while (job.next < end) {
            if (auto error = capture(job.columns[job.next++]); !error.empty()) return fail(std::move(error));
        }
        if (job.next < job.columns.size() || (job.rotation && first)) return outcome(Status::Pending);
    }

    // Refresh membership and any columns dirtied after their slice, using the final tick's pose.
    if (!first) job.columns = enumerate();
    auto [low, high, name, degraded] = cb.readDimensionRange(dim);
    if (high <= low) return fail("Invalid snapshot dimension height range");
    auto result                   = outcome(Status::Ready);
    result.dimensionId            = dim;
    result.degradedDimensionRange = degraded;
    result.sampledPose            = pose;
    auto& ctx                     = result.context;
    ctx.dimensionId               = dim;
    ctx.dimensionMinHeight        = low;
    ctx.dimensionMaxHeight        = high;
    ctx.dimensionName             = std::move(name);
    ctx.degradedDimensionRange    = degraded;
    ctx.x                         = pose->x;
    ctx.y                         = pose->y;
    ctx.z                         = pose->z;
    ctx.yaw                       = pose->yaw;
    ctx.pitch                     = pose->pitch;
    ctx.fov                       = pose->hasFov && std::isfinite(pose->fov) ? pose->fov : 70.f;

    Cache ready;
    for (auto key : job.columns) {
        if (auto error = capture(key); !error.empty()) return fail(std::move(error));
        auto const& column = job.staged.at(key);
        ready.emplace(key, column);
        result.levelChunkPackets.push_back(column->level);
        result.subChunkPackets.insert(result.subChunkPackets.end(), column->subs.begin(), column->subs.end());
    }
    // Prefer the caller's already remapped configuration over raw live duplicates.
    std::set<uint16_t> seen;
    for (auto const& p : request.configurationPackets)
        if (!p.payload.empty() && seen.insert(p.packetId).second) result.configurationPackets.push_back(p);
    for (auto& p : cb.collectConfigPackets())
        if (!p.payload.empty() && seen.insert(p.packetId).second) result.configurationPackets.push_back(std::move(p));
    result.entityPackets      = cb.captureActorSpawns(dim, request.remapSpec);
    result.localPlayerPayload = cb.captureLocalPlayer(request.remapSpec);
    if (!result.localPlayerPayload || result.localPlayerPayload->empty()) return fail("Missing local player payload");
    mAwaitingCommit = std::move(ready);
    mJob.reset();
    return result;
} catch (std::exception const& e) {
    mJob.reset();
    return outcome(Status::Failed, std::string("Snapshot capture failed: ") + e.what());
} catch (...) {
    mJob.reset();
    return outcome(Status::Failed, "Snapshot capture failed: unknown callback error");
}

} // namespace playback::platform::android::mc
