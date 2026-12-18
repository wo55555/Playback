#include "playback/core/recording/SnapshotStepper.h"

#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>


namespace playback::core::recording {
namespace {
namespace ids = core::protocol::PacketIds;
using Status  = RecordingSnapshotStatus;

WorldSnapshotStepResult outcome(Status status, std::string reason = {}) {
    WorldSnapshotStepResult result;
    result.status = status;
    result.error  = std::move(reason);
    return result;
}

bool sameSession(RecordingSessionIdentity const& a, RecordingSessionIdentity const& b) {
    return a.sessionId == b.sessionId && a.localPlayerTargetUuid == b.localPlayerTargetUuid;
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
    if (!sameSession(mRecording, request.session)) invalidateCache();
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

    if (id == ids::FullChunkData || id == ids::SubChunkPacket) {
        if (auto packet = decodeTerrainPacket(id, payload)) {
            for (auto const& [d, x, z] : packet->columns) markColumnDirty(d, x, z);
            return;
        }
    } else if (auto key = protocol::parseBlockUpdateColumn(id, payload)) {
        return markColumnDirty(dim, key->first, key->second);
    }
    // Malformed coordinates cannot safely identify a single cached column.
    if (dim != mDimension) return;
    mCommitted.clear();
    if (mJob) mJob->staged.clear();
    if (mAwaitingCommit) mAwaitingCommit->clear();
}

void SnapshotStepper::notifyCommitted(Result const& snapshot) {
    if (snapshot.generation != mGeneration || snapshot.status != Status::Ready || snapshot.dimensionId != mDimension
        || !mAwaitingCommit)
        return;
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
    if (!mJob || !mJob->rotation || !sameSession(mRecording, request.session) || request.dimensionId != mDimension) {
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
    if (!cb.isWorldReady || !cb.readLocalPose) return fail("Missing world readiness or pose callback");
    if (!cb.isWorldReady()) return outcome(Status::NotReady, "World is not ready");
    auto pose = cb.readLocalPose();
    if (!pose || !pose->valid || !pose->hasPosition || !std::isfinite(pose->y) || !std::isfinite(pose->yaw)
        || !std::isfinite(pose->pitch) || !(std::abs(pose->x) <= 30000016.f && std::abs(pose->z) <= 30000016.f))
        return outcome(Status::NotReady, "Live player pose is not ready");
    if (!cb.enumerateLoadedColumns || !cb.readDimensionProfile)
        return fail("Missing chunk enumeration or dimension callback");
    if (!cb.captureLocalPlayer) return fail("Missing local player callback");
    if (!cb.captureActorSpawns || !cb.readColumnState || !cb.serializeColumn)
        return fail("Missing actor or column callback");
    auto&      job = *mJob;
    auto const dim = request.dimensionId;
    auto const cx = chunkCoord(pose->x), cz = chunkCoord(pose->z);
    auto       columns  = cb.enumerateLoadedColumns(dim, cx, cz);
    auto       distance = [&](Key key) {
        double dx = double(key.first) - cx, dz = double(key.second) - cz;
        return dx * dx + dz * dz;
    };
    std::ranges::sort(columns, [&](Key a, Key b) {
        auto da = distance(a), db = distance(b);
        return da == db ? a < b : da < db;
    });
    columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
    // Recheck membership and fingerprints on every slice, including the closing pass.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(8);
    finish        = finish || ++job.slices >= 100;
    unsigned captured{};
    Cache    ready;
    for (auto key : columns) {
        auto [x, z] = key;
        auto state  = cb.readColumnState(dim, x, z);
        if (!state.ready()) {
            markColumnDirty(dim, x, z);
            continue;
        }
        auto cached = [&](Cache const& cache) -> std::shared_ptr<Column const> {
            auto it = cache.find(key);
            return it != cache.end() && it->second->fingerprint == state.fingerprint ? it->second : nullptr;
        };
        auto column = cached(job.staged);
        if (!column) column = cached(mCommitted);
        if (!column) {
            if (!finish && captured && (captured >= 8 || std::chrono::steady_clock::now() >= deadline))
                return outcome(Status::Pending);
            auto data = cb.serializeColumn(dim, x, z);
            if (!data || !data->validFor(dim, x, z))
                return fail("Invalid serialized column (" + std::to_string(x) + ", " + std::to_string(z) + ")");
            column = std::make_shared<Column>(Column{std::move(*data), state.fingerprint});
            job.staged.insert_or_assign(key, column);
            ++captured;
        }
        ready.emplace(key, std::move(column));
    }
    if (ready.empty() && request.pendingDimensionSnapshot && !finish)
        return outcome(Status::NotReady, "Waiting for dimension terrain");
    if (job.rotation && !finish && job.slices == 1) return outcome(Status::Pending);
    auto       profile = cb.readDimensionProfile(dim);
    auto const low = profile.bounds.minY, high = profile.bounds.maxY;
    bool const degraded = profile.bounds.degraded;
    if (profile.dimensionId != dim || !protocol::DimensionHeightBounds::validRange(low, high))
        return fail("Invalid snapshot dimension profile");
    auto result                   = outcome(Status::Ready);
    result.dimensionId            = dim;
    result.degradedDimensionRange = degraded;
    result.sampledPose            = pose;
    auto& ctx                     = result.context;
    ctx.dimensionId               = dim;
    ctx.dimensionMinHeight        = low;
    ctx.dimensionMaxHeight        = high;
    ctx.dimensionName             = std::move(profile.name);
    ctx.degradedDimensionRange    = degraded;
    ctx.x                         = pose->x;
    ctx.y                         = pose->y;
    ctx.z                         = pose->z;
    ctx.yaw                       = pose->yaw;
    ctx.pitch                     = pose->pitch;
    ctx.fov                       = pose->fovValid() ? pose->fov : 70.f;

    if (request.camera) {
        auto const& camera = *request.camera;
        auto        finite = [](float v) { return std::isfinite(v) ? v : 0.f; };
        ctx.cameraOffsetX  = finite(camera.offsetX);
        ctx.cameraOffsetY  = finite(camera.offsetY);
        ctx.cameraOffsetZ  = finite(camera.offsetZ);
        if (camera.fov > 1 && camera.fov < 179) ctx.fov = camera.fov;
        ctx.hasView   = camera.hasView;
        ctx.viewX     = finite(camera.viewX);
        ctx.viewY     = finite(camera.viewY);
        ctx.viewZ     = finite(camera.viewZ);
        ctx.viewYaw   = finite(camera.viewYaw);
        ctx.viewPitch = finite(camera.viewPitch);
    }
    for (auto key : columns) {
        auto it = ready.find(key);
        if (it == ready.end()) continue;
        auto const& column = it->second->packets;
        result.levelChunkPackets.push_back(column.level);
        result.subChunkPackets.insert(result.subChunkPackets.end(), column.subs.begin(), column.subs.end());
        if (!column.persistentChunk.empty()) result.persistentChunks.push_back(column.persistentChunk);
    }
    // Preserve configuration sequences and remapped payloads from the session store.
    result.configurationPackets = request.configurationPackets;
    auto supplement             = [&](uint16_t id, auto const& read) {
        if (!read || std::ranges::any_of(result.configurationPackets, [&](auto const& p) { return p.packetId == id; }))
            return;
        if (auto bytes = read()) result.configurationPackets.push_back({id, std::move(*bytes)});
    };
    supplement(ids::ItemRegistryPacket, cb.synthesizeItemRegistry);
    supplement(ids::DimensionDataPacket, cb.readDimensionDefinitions);
    protocol::WorldConfigurationStore config;
    for (auto const& p : result.configurationPackets) {
        std::string error;
        if ((p.packetId == ids::StartGame && !config.setStartGamePacket(p.payload, &error))
            || (p.packetId == ids::ItemRegistryPacket && !config.setItemRegistryPacket(p.payload, &error))
            || (p.packetId == ids::DimensionDataPacket && !config.setDimensionDataPacket(p.payload, &error)))
            return fail(std::move(error));
    }
    result.entityPackets      = cb.captureActorSpawns(dim, request.remapSpec);
    result.localPlayerPayload = cb.captureLocalPlayer(request.remapSpec);
    if (!result.localPlayerPayload || result.localPlayerPayload->empty()) return fail("Missing local player payload");
    result.generation = ++mGeneration;
    mAwaitingCommit   = std::move(ready);
    mJob.reset();
    return result;
} catch (std::exception const& e) {
    mJob.reset();
    return outcome(Status::Failed, std::string("Snapshot capture failed: ") + e.what());
} catch (...) {
    mJob.reset();
    return outcome(Status::Failed, "Snapshot capture failed: unknown callback error");
}

} // namespace playback::core::recording
