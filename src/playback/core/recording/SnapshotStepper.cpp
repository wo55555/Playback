#include "playback/core/recording/SnapshotStepper.h"

#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/model/PacketIds.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <optional>


namespace playback::core::recording {
namespace {
namespace ids = core::protocol::PacketIds;
using Status  = RecordingSnapshotStatus;
constexpr unsigned kMaxDirtyRefreshesPerColumn = 2;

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

struct TileEvent {
    int32_t  x;
    uint32_t y;
    int32_t  z, type, data;
};

bool readVarInt32(std::string_view& bytes, int32_t& value) {
    auto const raw = protocol::readVarUInt(bytes);
    if (!raw || *raw > UINT32_MAX) return false;
    value = static_cast<int32_t>(*raw >> 1) ^ -static_cast<int32_t>(*raw & 1u);
    return true;
}

bool readVarUint32(std::string_view& bytes, uint32_t& value) {
    auto const raw = protocol::readVarUInt(bytes);
    if (!raw || *raw > UINT32_MAX) return false;
    value = static_cast<uint32_t>(*raw);
    return true;
}

std::optional<std::vector<std::pair<int32_t, int32_t>>> parseUpdateSubChunkBlockColumns(std::string_view bytes) {
    constexpr uint32_t kMaxSubChunkBlockEntries = 4096u;
    int32_t            ox{}, oy{}, oz{};
    if (!readVarInt32(bytes, ox) || !readVarInt32(bytes, oy) || !readVarInt32(bytes, oz)) return {};

    std::vector<std::pair<int32_t, int32_t>> columns;
    columns.emplace_back(ox >> 4, oz >> 4);
    for (uint32_t layer = 0; layer < 2; ++layer) {
        uint32_t count{};
        if (!readVarUint32(bytes, count) || count > kMaxSubChunkBlockEntries || count > bytes.size() / 7u) return {};
        columns.reserve(columns.size() + count);
        for (uint32_t i = 0; i < count; ++i) {
            int32_t  x{}, z{};
            uint32_t y{}, runtimeId{}, flags{};
            if (!readVarInt32(bytes, x) || !readVarUint32(bytes, y) || !readVarInt32(bytes, z)
                || !readVarUint32(bytes, runtimeId) || !readVarUint32(bytes, flags) || !protocol::readVarUInt(bytes)
                || !protocol::readVarUInt(bytes)) {
                return {};
            }
            columns.emplace_back(x >> 4, z >> 4);
        }
    }
    if (!bytes.empty()) return {};
    std::sort(columns.begin(), columns.end());
    columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
    return columns;
}

std::optional<TileEvent> parseTileEvent(std::string_view bytes) {
    TileEvent event;
    if (!readVarInt32(bytes, event.x) || !readVarUint32(bytes, event.y) || !readVarInt32(bytes, event.z)
        || !readVarInt32(bytes, event.type) || !readVarInt32(bytes, event.data))
        return {};
    return event;
}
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
    Key const key{x, z};
    mCommitted.erase(key);
    if (mJob && mJob->dirtyRefreshes[key] < kMaxDirtyRefreshesPerColumn && mJob->dirtyQueued.insert(key).second) {
        mJob->ready.erase(key);
        mJob->dirtyQueue.push_back(key);
    }
    if (mAwaitingCommit) mAwaitingCommit->erase({x, z});
}

void SnapshotStepper::markColumnsDirtyFromPacket(uint16_t id, std::string_view payload, int32_t dim) {
    if (id != ids::FullChunkData && id != ids::SubChunkPacket && id != ids::UpdateBlock && id != ids::UpdateBlockSynced
        && id != ids::BlockActorData && id != ids::UpdateSubChunkBlocks && id != ids::TileEvent)
        return;

    if (id == ids::FullChunkData || id == ids::SubChunkPacket) {
        if (auto packet = decodeTerrainPacket(id, payload)) {
            for (auto const& [d, x, z] : packet->columns) markColumnDirty(d, x, z);
            return;
        }
    } else if (id == ids::TileEvent) {
        if (auto event = parseTileEvent(payload)) {
            int32_t const cx = event->x >> 4, cz = event->z >> 4;
            // A chest lid event can affect the other half of a double chest.
            bool const lid = event->type == 1;
            markColumnDirty(dim, cx, cz);
            if (lid || (event->x & 15) == 0) markColumnDirty(dim, cx - 1, cz);
            if (lid || (event->x & 15) == 15) markColumnDirty(dim, cx + 1, cz);
            if (lid || (event->z & 15) == 0) markColumnDirty(dim, cx, cz - 1);
            if (lid || (event->z & 15) == 15) markColumnDirty(dim, cx, cz + 1);
            return;
        }
    } else if (id == ids::UpdateSubChunkBlocks) {
        if (auto columns = parseUpdateSubChunkBlockColumns(payload)) {
            for (auto const& [cx, cz] : *columns) markColumnDirty(dim, cx, cz);
            return;
        }
    } else if (auto key = protocol::parseBlockUpdateColumn(id, payload)) {
        return markColumnDirty(dim, key->first, key->second);
    }
    // Malformed coordinates cannot safely identify a single cached column.
    if (dim != mDimension) return;
    mCommitted.clear();
    resetActiveJob();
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

void SnapshotStepper::resetActiveJob() {
    if (!mJob) return;
    // Keep a started rotation eligible for retry, but discard all staged work.
    bool const rotation = mJob->rotation;
    *mJob          = Job{};
    mJob->rotation = rotation;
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
    auto const deadline = std::chrono::steady_clock::now() + request.timeBudget;
    auto fail = [&](std::string reason) {
        mJob.reset();
        return outcome(Status::Failed, std::move(reason));
    };
    auto notReady = [&](std::string reason) {
        resetActiveJob();
        return outcome(Status::NotReady, std::move(reason));
    };
    if (!cb.isWorldReady || !cb.readLocalPose) return fail("Missing world readiness or pose callback");
    if (!cb.isWorldReady()) return notReady("World is not ready");
    auto pose = cb.readLocalPose();
    if (!pose || !pose->valid || !pose->hasPosition || !std::isfinite(pose->y) || !std::isfinite(pose->yaw)
        || !std::isfinite(pose->pitch) || !(std::abs(pose->x) <= 30000016.f && std::abs(pose->z) <= 30000016.f))
        return notReady("Live player pose is not ready");
    if (!cb.enumerateLoadedColumns || !cb.readDimensionProfile)
        return fail("Missing chunk enumeration or dimension callback");
    if (!cb.captureLocalPlayer) return fail("Missing local player callback");
    if (!cb.captureActorSpawns || !cb.readColumnState || !cb.serializeColumn)
        return fail("Missing actor or column callback");
    auto&      job = *mJob;
    auto const dim = request.dimensionId;
    ++job.slices;
    auto& columns = job.columns;
    auto& ready   = job.ready;
    auto distance = [&](Key key) {
        double dx = double(key.first) - job.center.first, dz = double(key.second) - job.center.second;
        return dx * dx + dz * dz;
    };
    auto nearer = [&](Key a, Key b) {
        auto da = distance(a), db = distance(b);
        return da == db ? a < b : da < db;
    };
    // A closing pass refreshes membership and fingerprints, reusing matching work from earlier slices.
    Cache previous;
    if (!job.columnsEnumerated || finish) {
        previous.swap(ready);
        job.center = {chunkCoord(pose->x), chunkCoord(pose->z)};
        columns    = cb.enumerateLoadedColumns(dim, job.center.first, job.center.second);
        std::ranges::sort(columns, nearer);
        columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
        job.cursor            = 0;
        job.columnsEnumerated = true;
        job.dirtyQueue.clear();
        job.dirtyQueued.clear();
    }
    unsigned captured{};
    bool     advanced{};
    while (job.cursor < columns.size() || !job.dirtyQueue.empty() || (!finish && job.verifyCursor < columns.size())) {
        bool const scanning  = job.cursor < columns.size();
        bool const dirty     = !scanning && !job.dirtyQueue.empty();
        bool const verifying = !scanning && !dirty;
        if (verifying && job.rotation && job.slices == 1) return outcome(Status::Pending);
        bool const atLimit = !finish && captured && captured >= request.maxColumnsPerSlice;
        if (!finish && advanced && ((!verifying && atLimit) || std::chrono::steady_clock::now() >= deadline))
            return outcome(Status::Pending);
        auto const key = dirty ? job.dirtyQueue.front() : columns[scanning ? job.cursor : job.verifyCursor];
        auto [x, z]    = key;
        auto state     = cb.readColumnState(dim, x, z);
        if (!state.ready()) {
            mCommitted.erase(key);
            ready.erase(key);
        } else {
            auto cached = [&](Cache const& cache) -> std::shared_ptr<Column const> {
                auto it = cache.find(key);
                return it != cache.end() && it->second->fingerprint == state.fingerprint ? it->second : nullptr;
            };
            // After the refresh cap, retain the staged copy and let live updates carry further edits.
            if (verifying && (cached(ready) || job.dirtyRefreshes[key] >= kMaxDirtyRefreshesPerColumn)) {
                ++job.verifyCursor;
                advanced = true;
                continue;
            }
            auto column = scanning ? cached(previous) : nullptr;
            if (scanning && !column) column = cached(mCommitted);
            if (!column) {
                if (atLimit || (!finish && advanced && std::chrono::steady_clock::now() >= deadline))
                    return outcome(Status::Pending);
                auto data = cb.serializeColumn(dim, x, z);
                if (!data || !data->validFor(dim, x, z))
                    return fail("Invalid serialized column (" + std::to_string(x) + ", " + std::to_string(z) + ")");
                column = std::make_shared<Column>(Column{std::move(*data), state.fingerprint});
                ++captured;
                if (verifying) ++job.dirtyRefreshes[key];
            }
            ready.insert_or_assign(key, std::move(column));
            if (dirty) {
                // Terrain observed after enumeration can introduce a new column.
                auto pos = std::lower_bound(columns.begin(), columns.end(), key, nearer);
                if (pos == columns.end() || *pos != key) {
                    if (pos < columns.begin() + job.verifyCursor) ++job.verifyCursor;
                    columns.insert(pos, key);
                }
            }
        }
        if (scanning) {
            ++job.cursor;
        } else if (dirty) {
            // Count unloaded attempts too, so repeated notifications cannot stall verification.
            ++job.dirtyRefreshes[key];
            job.dirtyQueue.pop_front();
            job.dirtyQueued.erase(key);
            job.cursor = columns.size();
        } else {
            ++job.verifyCursor;
        }
        advanced = true;
    }
    if (ready.empty() && request.pendingDimensionSnapshot && !finish) {
        return notReady("Waiting for dimension terrain");
    }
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
    result.configurationPackets =
        cb.readConfigurationPackets ? cb.readConfigurationPackets() : request.configurationPackets;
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
