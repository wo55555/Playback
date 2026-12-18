#include "FakeGame.h"

#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <new>
#include <thread>
#include <tuple>
#include <utility>

namespace playback::game {
namespace {
struct Task {
    WorldGuard                       guard;
    std::function<void()>            run;
    std::function<void(TaskOutcome)> done;
};
struct Capture {
    Ticket                                   ticket;
    FrameCaptureRequest                      request;
    std::function<void(FrameCaptureReceipt)> done;
};
struct Recording {
    Ticket                            ticket;
    std::function<void(AudioChunk)>   chunk;
    std::function<void(AudioReceipt)> done;
    std::uint64_t                     frames{};
    std::size_t                       producing{};
};
struct Overrides {
    std::optional<CameraPose>            camera;
    std::optional<WorldEnvironmentState> environment;
    core::model::SceneVisibility         visibility;
    std::map<std::uint64_t, bool>        hidden;
    SubjectSkinHudState                  skin;
    bool                                 hands{true};
};
using ChunkKey = std::tuple<std::int32_t, std::int32_t, std::int32_t, std::int8_t>;
struct ReplayTrace {
    std::vector<fake::SentPacket>               packets;
    std::vector<PersistentBlockUpdateData>      blocks;
    std::vector<PersistentItemUpdateData>       items;
    std::vector<EntityMoveSampleData>           moves;
    std::vector<fake::NativeChunkBatch>         batches;
    std::vector<MemorySoundPlayRequest>         sounds;
    std::vector<std::pair<std::uint64_t, bool>> visibility;
};
struct ReplayScript {
    ReplayResourcePackStatusData     packs;
    world::LaunchWorldStatus         launch;
    world::DimensionChangeStatus     dimension;
    std::optional<CameraPose>        camera;
    std::optional<core::model::Vec3> clip;
    ScreenState                      screen;
    world::ChunkDrainStatus          drain{world::ChunkDrainStatus::Idle};
    std::size_t                      queued{};
    SubChunkRequestBatch             requests;

    void cancelChunks() {
        drain  = world::ChunkDrainStatus::Idle;
        queued = 0;
    }
};
struct State {
    std::uint64_t                                    generation{1};
    std::uint64_t                                    sequence{};
    std::string                                      version{"fake"};
    std::string                                      platform{"offline"};
    std::string                                      locale{"en_US"};
    StoragePaths                                     paths;
    std::int64_t                                     steady{};
    std::int64_t                                     wall{};
    bool                                             touch{};
    std::vector<std::string>                         logs;
    std::vector<std::string>                         trace;
    std::vector<ResourcePackEntry>                   packs;
    std::vector<Error>                               mountFailures;
    bool                                             partialMount{};
    CapabilitySnapshot                               caps;
    Status                                           probe{okStatus()};
    SessionState                                     session;
    std::shared_ptr<IngressCallbacks>                ingress;
    std::size_t                                      packets{};
    std::size_t                                      injected{};
    std::deque<Task>                                 tasks;
    std::size_t                                      taskCount{};
    std::size_t                                      maxTasks{64};
    std::deque<Ticket>                               picks;
    std::size_t                                      maxPicks{64};
    std::map<std::uint64_t, Result<BlockPickResult>> results;
    std::optional<BlockPickResult>                   nextPick;
    bool                                             codec{};
    std::map<ChunkKey, SubChunkPayload>              chunks;
    LiveWorldSnapshot                                snapshot;
    CameraPose                                       pose;
    Overrides                                        overrides;
    InputAuthorityState                              input;
    bool                                             hideHud{};
    SurfaceMetrics                                   surface;
    IOverlayRenderer*                                renderer{};
    std::size_t                                      drawing{};
    std::deque<Capture>                              captures;
    std::size_t                                      maxCaptures{8};
    std::size_t                                      captureCount{};
    bool                                             thumbnailFrameCaptureAvailable{false};
    bool                                             exportFrameCaptureAvailable{false};
    std::optional<double>                            clock;
    bool                                             eco{};
    std::optional<float>                             gain;
    std::shared_ptr<Recording>                       active;
    std::deque<std::shared_ptr<Recording>>           recordings;
    std::size_t                                      receiptCount{};
    bool                                             resetting{};
    bool                                             released{};
    bool                                             captureConfigured{};
    bool                                             capabilitiesConfigured{};
    fake::RecordingInputs                            inputs;
    fake::RecordingState                             recording;
    fake::ReplayState                                replay;
    ReplayScript                                     script;
    ReplayTrace                                      replayTrace;
    std::map<std::string, Error>                     failures;
    TerrainCaptureOutput                             reconstructed;
    TerrainCaptureOutput                             stagedTerrain;
    RecordingTickDeltaData                           persistent;
    std::map<std::int32_t, RecordingTickDeltaData>   stagedUpdates;

    std::optional<Error>
    check(const char* primitive, const CapabilityState* cap = nullptr, std::optional<WorldGuard> guard = {}) {
        trace.emplace_back(primitive);
        if (released || resetting) return error(ErrorCode::Rejected, primitive, "context closed");
        if (guard && *guard != session.guard) return stale(primitive);
        if (cap && !cap->available) return unavailable(*cap, primitive);
        if (auto failure = failures.extract(primitive)) return std::move(failure.mapped());
        return std::nullopt;
    }

    State() {
        session.guard.generation = generation;
        caps.gameVersion         = version;
    }
    bool canCaptureFrame(bool forExport) const {
        return !released && (forExport ? exportFrameCaptureAvailable : thumbnailFrameCaptureAvailable);
    }
    Ticket issue() { return {generation, ++sequence}; }
    Error  error(ErrorCode code, std::string primitive, std::string reason) const {
        return makeError(code, version, std::move(primitive), std::move(reason));
    }
    Error unavailable(const CapabilityState& cap, const char* primitive) const {
        return error(
            ErrorCode::Unavailable,
            cap.primitive.empty() ? primitive : cap.primitive,
            cap.reason.empty() ? "capability unavailable" : cap.reason
        );
    }
    Error stale(const char* primitive) const {
        return error(ErrorCode::StaleSession, primitive, "expired world guard");
    }
    void finishPick(Result<BlockPickResult> result) {
        results.emplace(picks.front().sequence, std::move(result));
        picks.pop_front();
    }
    void changeSession(SessionState next) {
        if (session.guard != next.guard) {
            overrides   = {};
            replay.view = {};
            script.cancelChunks();
            script.requests = {};
            recording.cachedCamera.reset();
            recording.rotationGuard.reset();
            while (!picks.empty()) finishPick(error(ErrorCode::Cancelled, "requestBlockPick", "world changed"));
        }
        session = std::move(next);
    }
};
using Lock = std::unique_lock<std::mutex>;
} // namespace

struct Context : State {
    std::mutex                             mutex;
    std::condition_variable                idle;
    std::map<std::thread::id, std::size_t> depths;
    std::size_t                            inFlight{};

    bool settled() const {
        return !taskCount && picks.empty() && !captureCount && !receiptCount && !active && !inFlight;
    }
    // Admission and accounting share the queue lock. Nested dispatch on one thread
    // must leave that thread marked active until its outermost callback exits.
    template <class F>
    void dispatch(Lock& lock, F&& invoke) {
        auto it = depths.try_emplace(std::this_thread::get_id(), 0u).first;
        ++it->second;
        ++inFlight;
        lock.unlock();
        // Keep a failed test assertion from stranding a waiter during teardown.
        try {
            invoke();
        } catch (...) {
            lock.lock();
            if (!--it->second) depths.erase(it);
            --inFlight;
            idle.notify_all();
            throw;
        }
        lock.lock();
        if (!--it->second) depths.erase(it);
        --inFlight;
        idle.notify_all();
    }
};

namespace {
template <class T>
T take(std::deque<T>& queue) {
    auto item = std::move(queue.front());
    queue.pop_front();
    return item;
}

void finishTask(Context& c, Lock& lock, TaskOutcome outcome) {
    auto task = take(c.tasks);
    if (outcome == TaskOutcome::Executed && task.guard != c.session.guard) outcome = TaskOutcome::Cancelled;
    c.dispatch(lock, [&] {
        if (outcome == TaskOutcome::Executed) task.run();
        task.done(outcome);
        task = {};
    });
    --c.taskCount;
}

void finishFrame(Context& c, Lock& lock, ErrorCode code) {
    auto                capture = take(c.captures);
    FrameCaptureReceipt receipt;
    receipt.ticket     = capture.ticket;
    receipt.frameIndex = capture.request.frameIndex;
    receipt.width      = capture.request.targetWidth;
    receipt.height     = capture.request.targetHeight;
    const auto version = c.version;
    if (code != ErrorCode::None) receipt.error = c.error(code, "requestFrameCapture", "frame not delivered");
    c.dispatch(lock, [&] {
        if (code == ErrorCode::None) {
            try {
                receipt.rgbaBytes.resize(std::size_t{receipt.width} * receipt.height * 4);
            } catch (const std::bad_alloc&) {
                receipt.error = makeError(ErrorCode::Failed, version, "requestFrameCapture", "allocation failed");
            }
        }
        capture.done(std::move(receipt));
        capture.done = {};
    });
    --c.captureCount;
}

bool finishAudio(Context& c, Lock& lock, TaskOutcome outcome) {
    if (c.recordings.empty()) return false;
    if (c.recordings.front()->producing && c.depths.contains(std::this_thread::get_id())) return false;
    auto recording = take(c.recordings);
    if (c.active == recording) c.active.reset();
    c.idle.wait(lock, [&] { return !recording->producing; });
    AudioReceipt receipt{recording->ticket, outcome, recording->frames, {}};
    if (outcome != TaskOutcome::Executed) {
        auto code = ErrorCode::Cancelled;
        if (outcome == TaskOutcome::Evicted) code = ErrorCode::Evicted;
        if (outcome == TaskOutcome::Rejected) code = ErrorCode::Rejected;
        receipt.error = c.error(code, "startCapture", "capture terminated");
    }
    c.dispatch(lock, [&] {
        recording->done(std::move(receipt));
        recording.reset();
    });
    --c.receiptCount;
    return true;
}

template <class Handler, class Arg>
void emit(Context& c, Lock& lock, Handler IngressCallbacks::* member, const Arg& arg) {
    auto callbacks = c.ingress;
    if (!callbacks || !((*callbacks).*member)) return;
    c.dispatch(lock, [&] {
        ((*callbacks).*member)(arg);
        callbacks.reset();
    });
}
Status refresh(Context& c, Lock& lock) {
    c.trace.emplace_back("refreshCapabilities");
    ++c.caps.revision;
    const auto snapshot = c.caps;
    auto       status   = c.probe;
    emit(c, lock, &IngressCallbacks::onCapabilitiesChanged, snapshot);
    return status;
}
} // namespace

Context& activeContext() {
    static Context context;
    return context;
}
Context* createContext() {
    try {
        return new Context;
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void destroyContext(Context* context) {
    if (!context || context == &activeContext()) return;
    fake::reset(*context);
    delete context;
}

namespace system {
Result<StoragePaths> storagePaths(Context& c) {
    Lock lock(c.mutex);
    return c.paths;
}
std::int64_t steadyNowNs(Context& c) {
    Lock lock(c.mutex);
    return c.steady;
}
std::int64_t wallNowMs(Context& c) {
    Lock lock(c.mutex);
    return c.wall;
}
void log(Context& c, LogLevel, std::string_view message) {
    Lock lock(c.mutex);
    c.logs.emplace_back(message);
}
std::string gameVersion(Context& c) {
    Lock lock(c.mutex);
    return c.version;
}
std::int32_t protocolVersion(Context& c) {
    Lock lock(c.mutex);
    return c.inputs.protocolVersion;
}
Status beginRecordingPackCapture(Context& c, std::string_view path) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packEmbedding)) return *e;
    if (c.recording.stagingDir) return c.error(ErrorCode::Busy, __func__, "pack capture active");
    c.recording.stagingDir.emplace(path);
    c.recording.packsAborted.reset();
    c.recording.configPackets.clear();
    return okStatus();
}
Status observeRecordingPackConfigPackets(
    Context&                                                                c,
    const std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>>& packets
) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packEmbedding)) return *e;
    if (!c.recording.stagingDir) return c.error(ErrorCode::Rejected, __func__, "no pack capture");
    auto& saved = c.recording.configPackets;
    saved.insert(saved.end(), packets.begin(), packets.end());
    return okStatus();
}
Status cancelRecordingPackCapture(Context& c, bool aborted) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.recording.packsAborted = aborted;
    c.recording.stagingDir.reset();
    c.recording.configPackets.clear();
    return okStatus();
}
Result<PackExportOutput> takeRecordingPackExport(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packEmbedding)) return *e;
    if (!c.recording.stagingDir) return c.error(ErrorCode::Rejected, __func__, "no pack capture");
    PackExportOutput output;
    output.finalizeStagedPacks = [](std::string_view) {};
    output.writeResourcePacks  = [entries = c.inputs.packEntries, count = c.inputs.packCount](
                                    std::string_view,
                                    const PackExportOutput::EntryWriter& write,
                                    std::size_t&                         packs,
                                    std::size_t&                         written,
                                    std::uint64_t&                       bytes
                                ) {
        packs   = 0;
        written = 0;
        bytes   = 0;
        for (const auto& [name, data] : entries) {
            if (!write || !write(name, data.data(), data.size())) return;
            ++written;
            bytes += data.size();
        }
        packs = count;
    };
    c.recording.stagingDir.reset();
    return output;
}
std::string platformName(Context& c) {
    Lock lock(c.mutex);
    return c.platform;
}
std::string activeLocale(Context& c) {
    Lock lock(c.mutex);
    return c.locale;
}
bool isTouchPrimary(Context& c) {
    Lock lock(c.mutex);
    return c.touch;
}
Result<std::vector<ResourcePackEntry>> activeResourcePacks(Context& c) {
    Lock lock(c.mutex);
    if (!c.caps.resourcePacks.available) return c.unavailable(c.caps.resourcePacks, __func__);
    return c.packs;
}
Result<ResourcePackMountReport> mountResourcePacks(Context& c, const std::vector<ResourcePackEntry>& packs) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (!c.caps.resourcePacks.available) return c.unavailable(c.caps.resourcePacks, __func__);
    ResourcePackMountReport report;
    report.failures   = c.mountFailures;
    c.partialMount    = !report.failures.empty();
    report.allMounted = !c.partialMount;
    if (report.allMounted) {
        c.packs = packs;
        for (const auto& pack : packs) report.mountedIds.push_back(pack.uuid);
    }
    refresh(c, lock);
    return report;
}
Status unmountResourcePacks(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.replay.archivePath.clear();
    c.script.packs = {};
    c.packs.clear();
    c.partialMount = false;
    return refresh(c, lock);
}
Status mountReplayArchivePacks(Context& c, std::string_view path) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.resourcePacks)) return *e;
    c.replay.archivePath = path;
    auto& status         = c.script.packs;
    if (!c.mountFailures.empty()) {
        status.failedCount = static_cast<std::uint32_t>(c.mountFailures.size());
        status.error       = c.mountFailures.front().reason;
        status.loaded      = false;
    }
    c.partialMount = status.failedCount != 0 || !status.error.empty();
    const auto result =
        c.partialMount
            ? Status{c.error(ErrorCode::Failed, __func__, status.error.empty() ? "pack mount failed" : status.error)}
            : okStatus();
    auto refreshed = refresh(c, lock);
    return isOk(result) ? refreshed : result;
}
ReplayResourcePackStatusData replayResourcePackStatus(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    return c.script.packs;
}
Result<Ticket> postToGameThread(
    Context&                         c,
    WorldGuard                       guard,
    std::function<void()>            task,
    std::function<void(TaskOutcome)> completion
) {
    Lock lock(c.mutex);
    if (!task || !completion) return c.error(ErrorCode::InvalidArgument, __func__, "missing callback");
    if (c.resetting || c.released) return c.error(ErrorCode::Rejected, __func__, "context closed");
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.clientTick.available) return c.unavailable(c.caps.clientTick, __func__);
    auto ticket = c.issue();
    c.tasks.push_back({guard, std::move(task), std::move(completion)});
    ++c.taskCount;
    while (c.tasks.size() > c.maxTasks) finishTask(c, lock, TaskOutcome::Evicted);
    return ticket;
}
std::size_t pendingTaskCount(Context& c) {
    Lock lock(c.mutex);
    return c.taskCount;
}
Status drainTasks(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    while (!c.tasks.empty()) finishTask(c, lock, TaskOutcome::Shutdown);
    while (!c.picks.empty()) c.finishPick(c.error(ErrorCode::Cancelled, "requestBlockPick", "shutdown"));
    return okStatus();
}
bool isSettled(Context& c) {
    Lock lock(c.mutex);
    return c.settled();
}
} // namespace system

namespace client {
Status probeStartup(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    ++c.caps.revision;
    if (c.released && isOk(c.probe)) {
        if (!c.settled() || c.ingress || c.resetting || c.renderer)
            return c.error(ErrorCode::Busy, __func__, "context still active");
        ++c.generation;
        if (c.generation == c.session.guard.generation) ++c.generation;
        c.session.guard.generation = c.generation;
        c.sequence                 = 0;
        c.results.clear();
        c.nextPick.reset();
        c.thumbnailFrameCaptureAvailable = false;
        c.exportFrameCaptureAvailable    = false;
        c.released                       = false;
    }
    return c.probe;
}
CapabilitySnapshot capabilitySnapshot(Context& c) {
    Lock lock(c.mutex);
    return c.caps;
}
Status refreshCapabilities(Context& c, RefreshReason) {
    Lock lock(c.mutex);
    return refresh(c, lock);
}
SessionState sessionState(Context& c) {
    Lock lock(c.mutex);
    return c.session;
}
Status installIngress(Context& c, IngressCallbacks callbacks) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (c.ingress || c.resetting || c.released) return c.error(ErrorCode::Busy, __func__, "ingress unavailable");
    if (!callbacks.onClientTick && !callbacks.onPacket && !callbacks.onSessionChanged
        && !callbacks.onCapabilitiesChanged && !callbacks.onClientUpdate && !callbacks.onDimensionTransitionPending
        && !callbacks.onLocalViewFrame && !callbacks.onMemorySound)
        return c.error(ErrorCode::InvalidArgument, __func__, "missing callbacks");
    if (callbacks.onClientTick && !c.caps.clientTick.available) return c.unavailable(c.caps.clientTick, __func__);
    c.ingress = std::make_shared<IngressCallbacks>(std::move(callbacks));
    return okStatus();
}
Status detachIngress(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    auto detached = std::move(c.ingress);
    lock.unlock();
    return okStatus();
}
Status quiesceCallbacks(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (c.depths.contains(std::this_thread::get_id()))
        return c.error(ErrorCode::WrongThread, __func__, "callback cannot wait on itself");
    c.idle.wait(lock, [&] { return !c.inFlight; });
    return okStatus();
}
Status sendPacketToClient(Context& c, WorldGuard guard, std::uint32_t id, const std::uint8_t* data, std::size_t size) {
    Lock lock(c.mutex);
    // Legacy guard-only tests send packets without configuring a capability snapshot.
    if (auto e = c.check(__func__, c.capabilitiesConfigured ? &c.caps.packetReplay : nullptr, guard)) return *e;
    if (!data && size) return c.error(ErrorCode::InvalidArgument, __func__, "missing bytes");
    std::string payload;
    if (size) payload.assign(reinterpret_cast<const char*>(data), size);
    c.replayTrace.packets.push_back({id, std::move(payload), guard});
    ++c.packets;
    return okStatus();
}
Status setPacketCaptureEnabled(Context& c, bool enabled) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, enabled ? &c.caps.packetCapture : nullptr)) return *e;
    c.recording.packetCaptureEnabled = enabled;
    c.captureConfigured              = true;
    return okStatus();
}
Status setCapturePaused(Context& c, bool paused) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, paused ? &c.caps.packetCapture : nullptr)) return *e;
    c.recording.paused = paused;
    return okStatus();
}
Status setReplayIsolation(Context& c, bool enabled) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, enabled ? &c.caps.clientTick : nullptr)) return *e;
    c.recording.replayIsolation = enabled;
    c.replay.isolation          = {enabled, false, false};
    return okStatus();
}
Status setReplayIsolationState(Context& c, const ReplayIsolationState& state) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, state.active ? &c.caps.clientTick : nullptr)) return *e;
    c.recording.replayIsolation = state.active;
    c.replay.isolation          = state;
    return okStatus();
}
Status setSimulationPaused(Context& c, bool paused) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, paused ? &c.caps.clientTick : nullptr)) return *e;
    c.replay.simulationPaused = paused;
    return okStatus();
}
Status setSimulationTimeScale(Context& c, float scale) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, scale != 1.0f ? &c.caps.clientTick : nullptr)) return *e;
    if (!std::isfinite(scale) || scale < 0.0f) return c.error(ErrorCode::InvalidArgument, __func__, "invalid scale");
    c.replay.simulationTimeScale = scale;
    return okStatus();
}
Status setLevelSimPaused(Context& c, bool paused) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, paused ? &c.caps.seekFreeze : nullptr)) return *e;
    c.replay.levelSimPaused = paused;
    return okStatus();
}
Status setExportTimelineActive(Context& c, bool active) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, active ? &c.caps.exportClock : nullptr)) return *e;
    c.replay.exportTimelineActive = active;
    return okStatus();
}
Result<SubChunkRequestBatch> takeSubChunkRequests(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packetReplay)) return *e;
    return std::exchange(c.script.requests, {});
}
Status releaseResources(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (!c.settled() || c.ingress) return c.error(ErrorCode::Busy, __func__, "context still active");
    c.released          = true;
    c.captureConfigured = false;
    c.recording         = {};
    c.replay            = {};
    c.script            = {};
    c.reconstructed     = {};
    c.stagedTerrain     = {};
    c.persistent        = {};
    c.stagedUpdates.clear();
    c.failures.clear();
    c.overrides = {};
    c.input     = {};
    c.hideHud   = false;
    c.packs.clear();
    c.partialMount = false;
    return okStatus();
}
} // namespace client

namespace world {
namespace {
void clearTerrain(Context& c) {
    c.recording.stagedDimension.reset();
    c.recording.terrainPacket.reset();
    c.reconstructed = {};
    c.stagedTerrain = {};
}
void clearEntities(Context& c) {
    c.recording.entityPacket.reset();
    c.recording.pinnedPose.reset();
    c.recording.remapSpec = {};
    c.persistent          = {};
    c.stagedUpdates.clear();
}
void invalidate(Context& c) {
    c.recording.rotationGuard.reset();
    c.recording.committed.reset();
    c.recording.dirtyPackets.clear();
}
std::optional<Error>
checkRequest(Context& c, const char* name, WorldGuard guard, const WorldSnapshotStepRequest& request) {
    if (auto e = c.check(name, &c.caps.worldSnapshot, guard)) return e;
    if (request.dimensionId != guard.dimensionId || c.recording.session != request.session) return c.stale(name);
    return std::nullopt;
}
WorldSnapshotStepResult
step(Context& c, const WorldSnapshotStepRequest& request, const std::optional<WorldSnapshotStepResult>& fixture) {
    c.recording.lastRequest   = request;
    c.recording.workersActive = true;
    if (fixture) return *fixture;
    WorldSnapshotStepResult result;
    if (!c.session.worldReady) return result;
    result.status               = WorldSnapshotStatus::Ready;
    result.configurationPackets = request.configurationPackets;
    auto& ctx                   = result.context;
    ctx.dimensionId = result.dimensionId = request.dimensionId;
    ctx.dimensionName                    = c.session.dimensionName;
    ctx.dimensionMinHeight               = c.session.dimensionMinHeight;
    ctx.dimensionMaxHeight               = c.session.dimensionMaxHeight;
    ctx.degradedDimensionRange = result.degradedDimensionRange = c.session.degradedDimensionRange;
    ctx.x                                                      = c.pose.position.x;
    ctx.y                                                      = c.pose.position.y;
    ctx.z                                                      = c.pose.position.z;
    ctx.yaw                                                    = c.pose.yaw;
    ctx.pitch                                                  = c.pose.pitch;
    ctx.fov                                                    = c.pose.fov;
    if (c.pose.valid) result.sampledPose = ActorPoseSample{ctx.x, ctx.y, ctx.z, ctx.yaw, ctx.pitch, ctx.fov, true};
    return result;
}
} // namespace

Status beginRecordingSession(Context& c, const RecordingSessionInfo& session) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packetCapture)) return *e;
    if (c.recording.session) return c.error(ErrorCode::Busy, __func__, "recording active");
    invalidate(c);
    clearTerrain(c);
    clearEntities(c);
    c.recording.session = session;
    c.recording.stopKind.reset();
    c.recording.lastRequest.reset();
    c.recording.finalPass = false;
    return okStatus();
}
Status endRecordingSession(Context& c, RecordingStopKind kind) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.recording.session.reset();
    c.recording.stopKind = kind;
    invalidate(c);
    clearTerrain(c);
    clearEntities(c);
    return okStatus();
}
Result<std::optional<SerializedPacketData>> synthesizeItemRegistryPacket(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packetCodec, guard)) return *e;
    return c.inputs.itemRegistry;
}
Result<WorldSnapshotStepResult>
stepInitialWorldSnapshot(Context& c, WorldGuard guard, const WorldSnapshotStepRequest& request) {
    Lock lock(c.mutex);
    if (auto e = checkRequest(c, __func__, guard, request)) return *e;
    return step(c, request, c.inputs.initialSnapshot);
}
Status beginRotationWorldSnapshot(Context& c, WorldGuard guard, const WorldSnapshotStepRequest& request) {
    Lock lock(c.mutex);
    if (auto e = checkRequest(c, __func__, guard, request)) return *e;
    if (c.recording.rotationGuard) return c.error(ErrorCode::Busy, __func__, "rotation active");
    c.recording.rotationGuard = guard;
    c.recording.lastRequest   = request;
    c.recording.finalPass     = false;
    c.recording.workersActive = true;
    return okStatus();
}
Result<WorldSnapshotStepResult>
stepRotationWorldSnapshot(Context& c, WorldGuard guard, const WorldSnapshotStepRequest& request, bool finalPass) {
    Lock lock(c.mutex);
    if (auto e = checkRequest(c, __func__, guard, request)) return *e;
    if (c.recording.rotationGuard != guard) return c.error(ErrorCode::Rejected, __func__, "no active rotation");
    c.recording.finalPass = finalPass;
    auto result           = step(c, request, c.inputs.rotationSnapshot);
    if (result.status == WorldSnapshotStatus::Ready || result.status == WorldSnapshotStatus::Failed)
        c.recording.rotationGuard.reset();
    return result;
}
Status discardRotationWorldSnapshot(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.recording.rotationGuard.reset();
    return okStatus();
}
Status notifySnapshotCommitted(Context& c, const WorldSnapshotStepResult& snapshot) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.worldSnapshot)) return *e;
    if (snapshot.status != WorldSnapshotStatus::Ready)
        return c.error(ErrorCode::InvalidArgument, __func__, "snapshot not ready");
    c.recording.committed = snapshot;
    c.recording.dirtyPackets.clear();
    return okStatus();
}
Status releaseSnapshotWorkers(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.recording.rotationGuard.reset();
    c.recording.workersActive = false;
    return okStatus();
}
Status markSnapshotColumnsDirty(Context& c, std::uint16_t id, std::string_view payload) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.worldSnapshot)) return *e;
    c.recording.dirtyPackets.push_back({id, std::string(payload)});
    return okStatus();
}
Status invalidateSnapshotCache(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    invalidate(c);
    return okStatus();
}
Status notifyWorldSessionChanged(Context& c, std::uint64_t id) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    if (c.recording.worldSessionId != id) {
        invalidate(c);
        clearTerrain(c);
        clearEntities(c);
        c.recording.worldSessionId = id;
    }
    return okStatus();
}
Status notifyDimensionChanged(Context& c, std::int32_t oldId, std::int32_t newId) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    invalidate(c);
    c.recording.dimensionChange.emplace(oldId, newId);
    return okStatus();
}
Result<TerrainCaptureOutput>
handleTerrainCapturePacket(Context& c, std::uint16_t id, std::string_view payload, std::optional<std::int32_t> staged) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packetCodec)) return *e;
    if (staged && staged != c.recording.stagedDimension) return c.stale(__func__);
    c.recording.terrainPacket = SerializedPacketData{id, std::string(payload)};
    auto result               = c.inputs.terrain;
    if (result.disposition == TerrainCaptureDisposition::DeferredForReconstruction) {
        auto& queue       = staged ? c.stagedTerrain : c.reconstructed;
        queue.disposition = TerrainCaptureDisposition::ReconstructedImmediate;
        queue.packets.insert(queue.packets.end(), result.packets.begin(), result.packets.end());
        queue.persistentChunks
            .insert(queue.persistentChunks.end(), result.persistentChunks.begin(), result.persistentChunks.end());
        result.packets.clear();
        result.persistentChunks.clear();
    }
    return result;
}
Result<TerrainCaptureOutput> drainReconstructedTerrain(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packetCodec)) return *e;
    return std::exchange(c.reconstructed, {});
}
Status stageTerrainDimensionTransition(Context& c, std::int32_t id) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packetCodec)) return *e;
    if (c.recording.stagedDimension != id) c.stagedTerrain = {};
    c.recording.stagedDimension = id;
    return okStatus();
}
Status abortTerrainDimensionStaging(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.recording.stagedDimension.reset();
    c.stagedTerrain = {};
    return okStatus();
}
Status commitTerrainDimensionTransition(Context& c, std::int32_t id) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packetCodec)) return *e;
    if (c.recording.stagedDimension != id) return c.stale(__func__);
    c.recording.stagedDimension.reset();
    c.reconstructed = std::exchange(c.stagedTerrain, {});
    return okStatus();
}
Status clearTerrainCapture(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    clearTerrain(c);
    return okStatus();
}
Status observePacketForEntityUpdates(
    Context&                    c,
    std::uint16_t               id,
    std::string_view            payload,
    std::int32_t                dimension,
    const LocalPlayerRemapData& remap,
    std::optional<std::int32_t> staged
) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packetCodec)) return *e;
    c.recording.entityPacket    = SerializedPacketData{id, std::string(payload)};
    c.recording.entityDimension = dimension;
    c.recording.remapSpec       = remap;
    auto& pending               = staged ? c.stagedUpdates[*staged] : c.persistent;
    pending                     = c.inputs.persistentUpdates;
    return okStatus();
}
Status promoteStagedEntityUpdates(Context& c, std::int32_t id) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packetCodec)) return *e;
    if (auto node = c.stagedUpdates.extract(id)) c.persistent = std::move(node.mapped());
    return okStatus();
}
Status discardStagedEntityUpdates(Context& c, std::optional<std::int32_t> id) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    if (id) c.stagedUpdates.erase(*id);
    else c.stagedUpdates.clear();
    return okStatus();
}
Status clearEntitySamplingCaches(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    clearEntities(c);
    return okStatus();
}
Result<RecordingTickDeltaData> drainPersistentEntityUpdates(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.packetCodec)) return *e;
    return std::exchange(c.persistent, {});
}
Result<RecordingTickDeltaData> collectLiveEntityDelta(
    Context&                    c,
    WorldGuard                  guard,
    const ActorPoseSample*      pinnedPose,
    const LocalPlayerRemapData& remap
) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.worldSnapshot, guard)) return *e;
    if (pinnedPose) c.recording.pinnedPose = *pinnedPose;
    else c.recording.pinnedPose.reset();
    c.recording.remapSpec = remap;
    return c.inputs.liveDelta;
}
Status launchReplayWorld(Context& c, const LaunchWorldRequest& request) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.worldLaunch)) return *e;
    if (c.partialMount) return c.error(ErrorCode::Rejected, __func__, "incomplete resource packs");
    if (request.usePersistentChunks && (!c.caps.persistentChunks.available || !c.codec))
        return c.unavailable(c.caps.persistentChunks, __func__);
    c.replay.launchRequest = request;
    c.script.launch        = {LaunchWorldOutcome::Pending, {}, request.levelId};
    c.session.leaveDone    = false;
    return okStatus();
}
LaunchWorldStatus launchWorldStatus(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    return c.script.launch;
}
Status cancelWorldLaunch(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.script.launch = {};
    return okStatus();
}
Status deleteReplayWorld(Context& c, std::string_view levelId) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.worldLaunch)) return *e;
    if (levelId.empty()) return c.error(ErrorCode::InvalidArgument, __func__, "missing level id");
    if (c.session.inWorld && c.session.levelId == levelId) return c.error(ErrorCode::Busy, __func__, "world active");
    c.replay.deletedLevels.emplace_back(levelId);
    return okStatus();
}
Status leaveReplayWorld(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, nullptr, guard)) return *e;
    SessionState next;
    next.leaveDone     = true;
    c.script.launch    = {};
    c.script.dimension = {};
    next.guard         = {c.generation, guard.sessionId + 1, 0};
    c.changeSession(next);
    return okStatus();
}
Status changeDimension(Context& c, WorldGuard guard, const DimensionChangeRequest& request) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.dimensionChange, guard)) return *e;
    c.replay.dimensionRequest = request;
    c.script.dimension = {true, false, false, false, c.script.dimension.generation + 1, request.targetDimensionId, {}};
    return okStatus();
}
DimensionChangeStatus dimensionChangeStatus(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    return c.script.dimension;
}
Status retryDimensionChangeAck(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.dimensionChange, guard)) return *e;
    c.script.dimension.waitingForAck = false;
    c.session.waitingForDimensionAck = false;
    return okStatus();
}
Status cancelDimensionChange(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    const auto generation            = c.script.dimension.generation;
    c.script.dimension               = {};
    c.script.dimension.generation    = generation;
    c.session.waitingForDimensionAck = false;
    return okStatus();
}
Status applyPersistentBlockUpdates(
    Context&                                      c,
    WorldGuard                                    guard,
    std::int32_t                                  id,
    const std::vector<PersistentBlockUpdateData>& updates
) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.persistentBlocks, guard)) return *e;
    if (id != guard.dimensionId) return c.error(ErrorCode::InvalidArgument, __func__, "wrong dimension");
    auto& blocks = c.replayTrace.blocks;
    blocks.insert(blocks.end(), updates.begin(), updates.end());
    return okStatus();
}
Status
applyPersistentItemUpdate(Context& c, WorldGuard guard, std::int32_t id, const PersistentItemUpdateData& update) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.persistentItems, guard)) return *e;
    if (id != guard.dimensionId) return c.error(ErrorCode::InvalidArgument, __func__, "wrong dimension");
    c.replayTrace.items.push_back(update);
    return okStatus();
}
Status applyEntityMoveSample(Context& c, WorldGuard guard, const EntityMoveSampleData& sample) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.entityInterpolation, guard)) return *e;
    c.replayTrace.moves.push_back(sample);
    return okStatus();
}
Status enqueueNativeSubChunkInjection(
    Context&                          c,
    WorldGuard                        guard,
    std::int32_t                      id,
    std::vector<SerializedPacketData> packets,
    bool                              isSnapshot
) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.chunkInjection, guard)) return *e;
    if (id != guard.dimensionId) return c.error(ErrorCode::InvalidArgument, __func__, "wrong dimension");
    c.script.queued += packets.size();
    c.replayTrace.batches.push_back({guard, std::move(packets), isSnapshot});
    return okStatus();
}
ChunkDrainStatus drainNativeChunkInjection(Context& c, std::optional<std::int64_t> deadline, bool isExportSeek) {
    Lock lock(c.mutex);
    if (c.check(__func__, &c.caps.chunkInjection)) return ChunkDrainStatus::Failed;
    c.replay.deadlineSteadyNs = deadline;
    c.replay.isExportSeek     = isExportSeek;
    auto status               = c.script.drain;
    if (status == ChunkDrainStatus::Idle && c.script.queued) status = ChunkDrainStatus::Completed;
    if (status == ChunkDrainStatus::Completed || status == ChunkDrainStatus::CompletedYieldOneTick) {
        c.injected += c.script.queued;
        c.script.cancelChunks();
    }
    return status;
}
bool chunkInjectionHoldsReplay(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    return c.script.drain == ChunkDrainStatus::HoldsReplay;
}
bool isChunkInjectionSettled(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    return !c.script.queued && c.script.drain != ChunkDrainStatus::HoldsReplay
        && c.script.drain != ChunkDrainStatus::StreamingContinue && c.script.drain != ChunkDrainStatus::Failed;
}
Status flushNativeLandingChunks(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.chunkInjection, guard)) return *e;
    c.injected += c.script.queued;
    c.script.cancelChunks();
    return okStatus();
}
Status cancelNativeChunkInjection(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.script.cancelChunks();
    return okStatus();
}
Status resetReplayWorldState(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.script.cancelChunks();
    c.script.camera.reset();
    c.script.requests                = {};
    c.script.launch                  = {};
    c.script.dimension               = {};
    c.session.waitingForDimensionAck = false;
    c.replay.view                    = {};
    c.replay.seekBulkCatchUp         = false;
    c.overrides                      = {};
    return okStatus();
}
Status holdItemUseBetweenTicks(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.clientTick, guard)) return *e;
    return okStatus();
}
Status setSeekBulkCatchUp(Context& c, bool active) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, active ? &c.caps.clientTick : nullptr)) return *e;
    c.replay.seekBulkCatchUp = active;
    return okStatus();
}
Status injectSubChunk(Context& c, WorldGuard guard, const SubChunkPayload& payload) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.chunkInjection.available) return c.unavailable(c.caps.chunkInjection, __func__);
    if (payload.dimensionId != guard.dimensionId)
        return c.error(ErrorCode::InvalidArgument, __func__, "wrong dimension");
    ++c.injected;
    return okStatus();
}
Status notifySubChunkRequestManager(Context& c, WorldGuard guard, std::int32_t, std::int32_t, std::int8_t) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.chunkInjection.available) return c.unavailable(c.caps.chunkInjection, __func__);
    return okStatus();
}
Status markChunkDirty(Context& c, WorldGuard guard, std::int32_t, std::int32_t) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.chunkInjection.available) return c.unavailable(c.caps.chunkInjection, __func__);
    return okStatus();
}
Result<LiveWorldSnapshot> captureLiveWorldSnapshot(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.worldSnapshot.available) return c.unavailable(c.caps.worldSnapshot, __func__);
    auto snapshot  = c.snapshot;
    snapshot.guard = guard;
    return snapshot;
}
Result<std::vector<LiveActorSnapshot>> enumerateLiveActors(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.worldSnapshot.available) return c.unavailable(c.caps.worldSnapshot, __func__);
    return c.snapshot.actors;
}
Status resetEntityInterpolation(Context& c, WorldGuard guard, std::uint64_t) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.entityInterpolation.available) return c.unavailable(c.caps.entityInterpolation, __func__);
    return okStatus();
}
Result<Ticket> requestBlockPick(Context& c, WorldGuard guard, core::model::Vec3, core::model::Vec3) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.blockRaycast.available) return c.unavailable(c.caps.blockRaycast, __func__);
    if (c.resetting || c.released) return c.error(ErrorCode::Rejected, __func__, "context closed");
    auto ticket = c.issue();
    c.picks.push_back(ticket);
    while (c.picks.size() > c.maxPicks) c.finishPick(c.error(ErrorCode::Evicted, __func__, "queue full"));
    if (c.nextPick && !c.picks.empty()) {
        c.finishPick(*c.nextPick);
        c.nextPick.reset();
    }
    return ticket;
}
Result<BlockPickResult> pollBlockPickResult(Context& c, Ticket ticket) {
    Lock lock(c.mutex);
    if (ticket.generation != c.generation) return c.stale(__func__);
    auto node = c.results.extract(ticket.sequence);
    if (node) return std::move(node.mapped());
    for (auto pending : c.picks)
        if (pending.sequence == ticket.sequence) return c.error(ErrorCode::Busy, __func__, "pending");
    return c.error(ErrorCode::InvalidArgument, __func__, "unknown ticket");
}
Status writePersistentChunk(Context& c, WorldGuard guard, const SubChunkPayload& payload) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.persistentChunks.available || !c.codec) return c.unavailable(c.caps.persistentChunks, __func__);
    if (guard.dimensionId != payload.dimensionId)
        return c.error(ErrorCode::InvalidArgument, __func__, "wrong dimension");
    c.chunks[{guard.dimensionId, payload.chunkX, payload.chunkZ, payload.subChunkY}] = payload;
    return okStatus();
}
Result<SubChunkPayload>
readPersistentChunk(Context& c, WorldGuard guard, std::int32_t x, std::int32_t z, std::int8_t y) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.persistentChunks.available || !c.codec) return c.unavailable(c.caps.persistentChunks, __func__);
    auto it = c.chunks.find({guard.dimensionId, x, z, y});
    if (it == c.chunks.end()) return c.error(ErrorCode::Unavailable, __func__, "missing chunk");
    return it->second;
}
} // namespace world

namespace view {
Result<CameraPose> captureClientCamera(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.observerPose, guard)) return *e;
    if (!c.script.camera) return c.error(ErrorCode::Unavailable, __func__, "client camera capture not configured");
    return *c.script.camera;
}
Result<core::model::Vec3> clipCameraRay(Context& c, WorldGuard guard, core::model::Vec3, core::model::Vec3 target) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.blockRaycast, guard)) return *e;
    return c.script.clip.value_or(target);
}
Status setObserverPosition(Context& c, WorldGuard guard, const CameraPose& pose) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.observerPose, guard)) return *e;
    c.replay.view.observer = pose;
    return okStatus();
}
Status setThirdPerson(Context& c, WorldGuard guard, bool enabled) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.observerPose, guard)) return *e;
    c.replay.view.thirdPerson = enabled;
    return okStatus();
}
Status setFollowPresentation(Context& c, WorldGuard guard, const FollowPresentationState& state) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.observerPose, guard)) return *e;
    c.replay.view.follow = state;
    return okStatus();
}
Status setParticlesHidden(Context& c, WorldGuard guard, bool hidden) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, hidden ? &c.caps.hideParticles : nullptr, guard)) return *e;
    c.replay.view.particlesHidden = hidden;
    return okStatus();
}
Status clearParticles(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.hideParticles, guard)) return *e;
    return okStatus();
}
Status setParticleAgingPaused(Context& c, WorldGuard guard, bool paused) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, paused ? &c.caps.particleAging : nullptr, guard)) return *e;
    c.replay.view.particleAgingPaused = paused;
    return okStatus();
}
ScreenState queryScreenState(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    return c.script.screen;
}
Status setScreenPreviewActive(Context& c, bool active) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, active ? &c.caps.screenPreview : nullptr)) return *e;
    c.replay.screenPreviewActive    = active;
    c.script.screen.isReplayPreview = active;
    return okStatus();
}
Status setEntityVisibility(Context& c, WorldGuard guard, std::uint64_t id, bool visible) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.subjectHidden, guard)) return *e;
    c.replay.view.entityVisibility[id] = visible;
    c.replayTrace.visibility.emplace_back(id, visible);
    return okStatus();
}
Status clearEntityVisibility(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.replay.view.entityVisibility.clear();
    return okStatus();
}
Result<ViewRotation> readLocalViewRotation(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.observerPose, guard)) return *e;
    return ViewRotation{c.pose.pitch, c.pose.yaw, c.pose.valid};
}
int localViewSampleRate(Context& c) {
    Lock lock(c.mutex);
    return c.caps.observerPose.available && !c.released ? c.inputs.localViewSampleRate : 0;
}
Result<std::optional<RecordingCameraSample>>
captureRecordingCameraSample(Context& c, WorldGuard guard, const CameraPose* pinnedPose) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.observerPose, guard)) return *e;
    auto& sample = c.recording.cachedCamera;
    if (c.inputs.camera) sample = c.inputs.camera;
    else if (c.pose.valid) {
        const auto& pose   = c.pose;
        const auto& anchor = pinnedPose && pinnedPose->valid ? pinnedPose->position : pose.position;
        sample             = RecordingCameraSample{
            pose.position.x - anchor.x,
            pose.position.y - anchor.y,
            pose.position.z - anchor.z,
            pose.fov,
            true,
            pose.position.x,
            pose.position.y,
            pose.position.z,
            pose.yaw,
            pose.pitch
        };
    }
    return sample;
}
Status resetRecordingCameraSampleCache(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.recording.cachedCamera.reset();
    return okStatus();
}
Status setCameraOverride(Context& c, WorldGuard guard, const CameraPose& pose) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.observerPose.available) return c.unavailable(c.caps.observerPose, __func__);
    if (pose.roll != 0 && !c.caps.cameraRoll.available) return c.unavailable(c.caps.cameraRoll, __func__);
    c.overrides.camera = pose;
    return okStatus();
}
Status clearCameraOverride(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (guard != c.session.guard) return c.stale(__func__);
    c.overrides.camera.reset();
    return okStatus();
}
Result<CameraPose> liveCameraPose(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.observerPose.available) return c.unavailable(c.caps.observerPose, __func__);
    return c.pose;
}
Status resetMovementCorrection(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.observerPose.available) return c.unavailable(c.caps.observerPose, __func__);
    return okStatus();
}
Status setInputAuthority(Context& c, const InputAuthorityState& state) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    c.input = state;
    return okStatus();
}
Status releaseInputForFocusLoss(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    c.input.consumeAllInput = false;
    c.input.uiHitRects.clear();
    c.input.passthroughExclusions.clear();
    return okStatus();
}
Status setForceHideHud(Context& c, bool hidden) {
    Lock lock(c.mutex);
    c.hideHud = hidden;
    return okStatus();
}
Status setSceneVisibility(Context& c, WorldGuard guard, const core::model::SceneVisibility& visibility) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (visibility.hideParticles && !c.caps.hideParticles.available)
        return c.unavailable(c.caps.hideParticles, __func__);
    c.overrides.visibility = visibility;
    return okStatus();
}
Status setSubjectHidden(Context& c, WorldGuard guard, std::uint64_t id, bool hidden) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.subjectHidden.available) return c.unavailable(c.caps.subjectHidden, __func__);
    c.overrides.hidden[id] = hidden;
    return okStatus();
}
Status setObserverSkinAndHud(Context& c, WorldGuard guard, const SubjectSkinHudState& state) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.observerSkinHud.available) return c.unavailable(c.caps.observerSkinHud, __func__);
    c.overrides.skin = state;
    return okStatus();
}
Status setFirstPersonHandsVisible(Context& c, WorldGuard guard, bool visible) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.firstPersonHands.available) return c.unavailable(c.caps.firstPersonHands, __func__);
    c.overrides.hands = visible;
    return okStatus();
}
Status applyWorldEnvironment(Context& c, WorldGuard guard, const WorldEnvironmentState& state) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (state.hideParticles && !c.caps.hideParticles.available) return c.unavailable(c.caps.hideParticles, __func__);
    if (state.solidSky && !c.caps.solidSky.available) return c.unavailable(c.caps.solidSky, __func__);
    c.overrides.environment = state;
    return okStatus();
}
Status restoreWorldEnvironment(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (guard != c.session.guard) return c.stale(__func__);
    c.overrides.environment.reset();
    return okStatus();
}
} // namespace view

namespace render {
Result<SurfaceMetrics> surfaceMetrics(Context& c) {
    Lock lock(c.mutex);
    return c.surface;
}
Status registerOverlayRenderer(Context& c, IOverlayRenderer& renderer) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (c.renderer) return c.error(ErrorCode::Busy, __func__, "renderer registered");
    c.renderer = &renderer;
    return okStatus();
}
Status unregisterOverlayRenderer(Context& c, IOverlayRenderer& renderer) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (c.drawing) return c.error(ErrorCode::Busy, __func__, "draw in progress");
    if (c.renderer && c.renderer != &renderer)
        return c.error(ErrorCode::InvalidArgument, __func__, "different renderer");
    c.renderer = nullptr;
    return okStatus();
}
bool canCaptureFrame(Context& ctx, bool forExport) {
    Lock lock(ctx.mutex);
    return ctx.canCaptureFrame(forExport);
}
Result<Ticket>
requestFrameCapture(Context& c, FrameCaptureRequest request, std::function<void(FrameCaptureReceipt)> completion) {
    Lock lock(c.mutex);
    if (!completion) return c.error(ErrorCode::InvalidArgument, __func__, "missing callback");
    if (c.resetting || c.released) return c.error(ErrorCode::Rejected, __func__, "context closed");
    if (!c.canCaptureFrame(request.forExport)) return c.error(ErrorCode::Unavailable, __func__, "capture unavailable");
    if (!request.targetWidth) request.targetWidth = c.surface.width;
    if (!request.targetHeight) request.targetHeight = c.surface.height;
    if (!request.targetWidth || !request.targetHeight
        || request.targetWidth > std::vector<std::uint8_t>().max_size() / 4 / request.targetHeight)
        return c.error(ErrorCode::InvalidArgument, __func__, "invalid dimensions");
    auto ticket = c.issue();
    c.captures.push_back({ticket, request, std::move(completion)});
    ++c.captureCount;
    while (c.captures.size() > c.maxCaptures) finishFrame(c, lock, ErrorCode::Evicted);
    return ticket;
}
std::size_t pendingCaptureCount(Context& c) {
    Lock lock(c.mutex);
    return c.captureCount;
}
Status drainCaptures(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    while (!c.captures.empty()) finishFrame(c, lock, ErrorCode::Cancelled);
    return okStatus();
}
Status setExportClockOverride(Context& c, double seconds) {
    Lock lock(c.mutex);
    if (!std::isfinite(seconds) || seconds < 0) return c.error(ErrorCode::InvalidArgument, __func__, "invalid clock");
    if (!c.caps.exportClock.available) return c.unavailable(c.caps.exportClock, __func__);
    c.clock = seconds;
    return okStatus();
}
Status clearExportClockOverride(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    c.clock.reset();
    return okStatus();
}
Status setExportEcoMode(Context& c, bool enabled) {
    Lock lock(c.mutex);
    c.eco = enabled;
    return okStatus();
}
Status releaseRenderResources(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (c.captureCount || c.drawing || c.renderer)
        return c.error(ErrorCode::Busy, __func__, "render resources still active");
    c.clock.reset();
    c.eco = false;
    return okStatus();
}
} // namespace render

namespace audio {
Status setListener(Context& c, const AudioListenerData& listener) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, listener.valid ? &c.caps.nativeSpatialAudio : nullptr)) return *e;
    c.replay.listener = listener;
    return okStatus();
}
Status playMemorySound(Context& c, const MemorySoundPlayRequest& request) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__, &c.caps.memoryAudio)) return *e;
    if (!request.bytes.empty()) c.replay.memorySoundCache[request.contentHash] = request.bytes;
    else if (!c.replay.memorySoundCache.contains(request.contentHash))
        return c.error(ErrorCode::Unavailable, __func__, "missing sound bytes");
    c.replayTrace.sounds.push_back(request);
    return okStatus();
}
Status clearMemorySoundCache(Context& c) {
    Lock lock(c.mutex);
    if (auto e = c.check(__func__)) return *e;
    c.replay.memorySoundCache.clear();
    return okStatus();
}
Result<Ticket>
startCapture(Context& c, std::function<void(AudioChunk)> chunk, std::function<void(AudioReceipt)> completion) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (!chunk || !completion) return c.error(ErrorCode::InvalidArgument, __func__, "missing callback");
    if (!c.caps.fmodCapture.available) return c.unavailable(c.caps.fmodCapture, __func__);
    if (c.active || c.resetting || c.released) return c.error(ErrorCode::Busy, __func__, "capture unavailable");
    auto ticket = c.issue();
    c.active    = std::make_shared<Recording>(Recording{ticket, std::move(chunk), std::move(completion)});
    c.recordings.push_back(c.active);
    ++c.receiptCount;
    return ticket;
}
Status stopCapture(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    c.active.reset();
    return okStatus();
}
Status setMasterGain(Context& c, float gain) {
    Lock lock(c.mutex);
    if (!std::isfinite(gain) || gain < 0.0f) return c.error(ErrorCode::InvalidArgument, __func__, "invalid gain");
    c.gain = gain;
    return okStatus();
}
Status flushGainRelease(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    c.gain.reset();
    return okStatus();
}
std::size_t pendingReceiptCount(Context& c) {
    Lock lock(c.mutex);
    return c.receiptCount;
}
Status drainReceipts(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (c.depths.contains(std::this_thread::get_id()))
        return c.error(ErrorCode::WrongThread, __func__, "inside callback");
    c.active.reset();
    while (finishAudio(c, lock, TaskOutcome::Shutdown)) {}
    return okStatus();
}
Status releaseAudioResources(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (c.gain || c.receiptCount) return c.error(ErrorCode::Busy, __func__, "audio resources still active");
    c.replay.listener = {};
    c.replay.memorySoundCache.clear();
    return okStatus();
}
} // namespace audio

namespace fake {
ScopedFakeContext::ScopedFakeContext() {
    if (!ctx) throw std::bad_alloc();
}
void reset(Context& c) {
    Lock lock(c.mutex);
    if (c.resetting || c.depths.contains(std::this_thread::get_id())) return;
    c.resetting  = true;
    auto ingress = std::move(c.ingress);
    c.active.reset();
    c.renderer = nullptr;
    c.idle.wait(lock, [&] { return !c.inFlight; });
    while (!c.tasks.empty()) finishTask(c, lock, TaskOutcome::Shutdown);
    while (!c.captures.empty()) finishFrame(c, lock, ErrorCode::Cancelled);
    while (finishAudio(c, lock, TaskOutcome::Shutdown)) {}
    auto generation            = c.generation + 1;
    static_cast<State&>(c)     = State{};
    c.generation               = generation;
    c.session.guard.generation = generation;
    lock.unlock();
}
void setGameVersion(Context& c, std::string version) {
    Lock lock(c.mutex);
    c.version          = std::move(version);
    c.caps.gameVersion = c.version;
}
void setPlatformName(Context& c, std::string name) {
    Lock lock(c.mutex);
    c.platform = std::move(name);
}
void setStoragePaths(Context& c, StoragePaths paths) {
    Lock lock(c.mutex);
    c.paths = std::move(paths);
}
void setSteadyNowNs(Context& c, std::int64_t ns) {
    Lock lock(c.mutex);
    c.steady = ns;
}
void setWallNowMs(Context& c, std::int64_t ms) {
    Lock lock(c.mutex);
    c.wall = ms;
}
void setTouchPrimary(Context& c, bool touch) {
    Lock lock(c.mutex);
    c.touch = touch;
}
void setLocale(Context& c, std::string locale) {
    Lock lock(c.mutex);
    c.locale = std::move(locale);
}
void setProbeResult(Context& c, Status status) {
    Lock lock(c.mutex);
    c.probe = std::move(status);
}
void setCapabilities(Context& c, CapabilitySnapshot caps) {
    Lock lock(c.mutex);
    if (caps.gameVersion.empty()) caps.gameVersion = c.version;
    c.capabilitiesConfigured = true;
    c.caps                   = std::move(caps);
}
void setAllCapabilitiesAvailable(Context& c, bool enabled, std::string reason) {
    Lock lock(c.mutex);
    if (!enabled && reason.empty()) reason = "disabled";
    c.capabilitiesConfigured = true;
    auto& caps               = c.caps;
    caps.gameVersion         = c.version;
    auto set = [&](CapabilityState& cap, const char* name) { cap = {enabled, c.version, name, reason}; };
    set(caps.clientTick, "clientTick");
    set(caps.worldLaunch, "worldLaunch");
    set(caps.dimensionChange, "dimensionChange");
    set(caps.chunkInjection, "chunkInjection");
    set(caps.persistentChunks, "persistentChunks");
    set(caps.worldSnapshot, "worldSnapshot");
    set(caps.observerPose, "observerPose");
    set(caps.cameraRoll, "cameraRoll");
    set(caps.hideParticles, "hideParticles");
    set(caps.solidSky, "solidSky");
    set(caps.seekFreeze, "seekFreeze");
    set(caps.subjectHidden, "subjectHidden");
    set(caps.entityInterpolation, "entityInterpolation");
    set(caps.observerSkinHud, "observerSkinHud");
    set(caps.firstPersonHands, "firstPersonHands");
    set(caps.resourcePacks, "resourcePacks");
    set(caps.fmodCapture, "fmodCapture");
    set(caps.exportClock, "exportClock");
    set(caps.screenPreview, "screenPreview");
    set(caps.blockRaycast, "blockRaycast");
    set(caps.packetCapture, "packetCapture");
    set(caps.packetCodec, "packetCodec");
    set(caps.packEmbedding, "packEmbedding");
    set(caps.asyncExport, "asyncExport");
    set(caps.packetReplay, "packetReplay");
    set(caps.persistentBlocks, "persistentBlocks");
    set(caps.persistentItems, "persistentItems");
    set(caps.memoryAudio, "memoryAudio");
    set(caps.nativeSpatialAudio, "nativeSpatialAudio");
    set(caps.particleAging, "particleAging");
    c.thumbnailFrameCaptureAvailable = enabled;
    c.exportFrameCaptureAvailable    = enabled;
}
void setMaxPendingTasks(Context& c, std::size_t n) {
    Lock lock(c.mutex);
    c.maxTasks = n;
}
void setFrameCaptureAvailable(Context& ctx, bool available, bool forExport) {
    Lock lock(ctx.mutex);
    if (forExport) ctx.exportFrameCaptureAvailable = available;
    else ctx.thumbnailFrameCaptureAvailable = available;
}
void setMaxPendingCaptures(Context& c, std::size_t n) {
    Lock lock(c.mutex);
    c.maxCaptures = n;
}
void setMaxPendingPicks(Context& c, std::size_t n) {
    Lock lock(c.mutex);
    c.maxPicks = n;
}
void setSessionState(Context& c, SessionState session) {
    Lock lock(c.mutex);
    c.changeSession(std::move(session));
}
WorldGuard advanceWorldGuard(Context& c, std::int32_t dimensionId) {
    Lock lock(c.mutex);
    auto session        = c.session;
    session.dimensionId = dimensionId;
    session.guard       = {c.generation, session.guard.sessionId + 1, dimensionId};
    c.changeSession(session);
    return session.guard;
}
void setSurfaceMetrics(Context& c, SurfaceMetrics metrics) {
    Lock lock(c.mutex);
    c.surface = metrics;
}
void setLiveCameraPose(Context& c, CameraPose pose) {
    Lock lock(c.mutex);
    c.pose = pose;
}
void setLiveWorldSnapshot(Context& c, LiveWorldSnapshot snapshot) {
    Lock lock(c.mutex);
    c.snapshot = std::move(snapshot);
}
void setLiveActors(Context& c, std::vector<LiveActorSnapshot> actors) {
    Lock lock(c.mutex);
    c.snapshot.actors = std::move(actors);
}
void setNextBlockPickResult(Context& c, BlockPickResult result) {
    Lock lock(c.mutex);
    if (c.picks.empty()) c.nextPick = result;
    else c.finishPick(result);
}
void setMountFailures(Context& c, std::vector<Error> failures) {
    Lock lock(c.mutex);
    c.mountFailures = std::move(failures);
}
void setPersistentCodecReady(Context& c, bool ready) {
    Lock lock(c.mutex);
    c.codec = ready;
}
ReplayState replayState(Context& c) {
    Lock lock(c.mutex);
    return c.replay;
}
void pushSubChunkRequest(Context& c, std::string payload) {
    Lock lock(c.mutex);
    c.script.requests.payloads.push_back(std::move(payload));
    ++c.script.requests.totalCount;
}
void setReplayResourcePackStatus(Context& c, ReplayResourcePackStatusData status) {
    Lock lock(c.mutex);
    c.script.packs = std::move(status);
}
void setLaunchWorldStatus(Context& c, world::LaunchWorldStatus status) {
    Lock lock(c.mutex);
    c.script.launch = std::move(status);
}
void setDimensionChangeStatus(Context& c, world::DimensionChangeStatus status) {
    Lock lock(c.mutex);
    c.session.waitingForDimensionAck = status.waitingForAck;
    c.script.dimension               = std::move(status);
}
void setClientCameraCapture(Context& c, CameraPose pose) {
    Lock lock(c.mutex);
    c.script.camera = pose;
}
void setCameraRayClip(Context& c, std::optional<core::model::Vec3> clip) {
    Lock lock(c.mutex);
    c.script.clip = clip;
}
void setScreenState(Context& c, ScreenState screen) {
    Lock lock(c.mutex);
    c.script.screen = std::move(screen);
}
void setChunkDrainStatus(Context& c, world::ChunkDrainStatus status) {
    Lock lock(c.mutex);
    c.script.drain = status;
}
void failNextReplayCall(Context& c, std::string primitive, ErrorCode code, std::string reason) {
    failNextRecordingCall(c, std::move(primitive), code, std::move(reason));
}
std::vector<SentPacket> traceSentPackets(Context& c) {
    Lock lock(c.mutex);
    return c.replayTrace.packets;
}
std::vector<PersistentBlockUpdateData> tracePersistentBlocks(Context& c) {
    Lock lock(c.mutex);
    return c.replayTrace.blocks;
}
std::vector<PersistentItemUpdateData> tracePersistentItems(Context& c) {
    Lock lock(c.mutex);
    return c.replayTrace.items;
}
std::vector<EntityMoveSampleData> traceEntityMoves(Context& c) {
    Lock lock(c.mutex);
    return c.replayTrace.moves;
}
std::vector<NativeChunkBatch> traceNativeChunks(Context& c) {
    Lock lock(c.mutex);
    return c.replayTrace.batches;
}
std::vector<MemorySoundPlayRequest> traceMemorySounds(Context& c) {
    Lock lock(c.mutex);
    return c.replayTrace.sounds;
}
std::vector<std::pair<std::uint64_t, bool>> traceEntityVisibility(Context& c) {
    Lock lock(c.mutex);
    return c.replayTrace.visibility;
}
void setRecordingInputs(Context& c, RecordingInputs inputs) {
    Lock lock(c.mutex);
    c.inputs = std::move(inputs);
}
RecordingState recordingState(Context& c) {
    Lock lock(c.mutex);
    return c.recording;
}
void failNextRecordingCall(Context& c, std::string primitive, ErrorCode code, std::string reason) {
    Lock lock(c.mutex);
    if (code == ErrorCode::None) c.failures.erase(primitive);
    else c.failures.insert_or_assign(primitive, c.error(code, primitive, std::move(reason)));
}
void emitClientUpdate(Context& c, const ClientUpdateSample& update) {
    Lock lock(c.mutex);
    auto sample = update;
    if (sample.guard == WorldGuard{}) sample.guard = c.session.guard;
    if (sample.guard != c.session.guard) return;
    emit(c, lock, &IngressCallbacks::onClientUpdate, sample);
}
void emitDimensionTransitionPending(Context& c, std::int32_t id) {
    Lock lock(c.mutex);
    emit(c, lock, &IngressCallbacks::onDimensionTransitionPending, id);
}
void emitLocalViewFrame(Context& c, float alpha) {
    Lock lock(c.mutex);
    if (c.recording.paused || c.recording.replayIsolation) return;
    emit(c, lock, &IngressCallbacks::onLocalViewFrame, alpha);
}
void emitMemorySound(Context& c, const MemorySoundEvent& sound) {
    Lock lock(c.mutex);
    if (c.recording.paused || c.recording.replayIsolation || (!sound.data && sound.size)) return;
    emit(c, lock, &IngressCallbacks::onMemorySound, sound);
}
void emitClientTick(Context& c, const TickSample& tick) {
    Lock lock(c.mutex);
    if (tick.guard.generation && tick.guard.generation != c.session.guard.generation) return;
    emit(c, lock, &IngressCallbacks::onClientTick, tick);
}
void emitPacket(Context& c, const PacketView& packet) {
    Lock lock(c.mutex);
    if (c.recording.replayIsolation || (c.captureConfigured && !c.recording.packetCaptureEnabled)) return;
    emit(c, lock, &IngressCallbacks::onPacket, packet);
}
void emitSessionChanged(Context& c, const SessionState& session) {
    Lock lock(c.mutex);
    if (!c.ingress) return;
    if (session.guard.generation && session.guard.generation < c.generation) return;
    auto original = std::weak_ptr<IngressCallbacks>(c.ingress);
    c.changeSession(session);
    refresh(c, lock);
    if (original.lock() == c.ingress && session.guard == c.session.guard)
        emit(c, lock, &IngressCallbacks::onSessionChanged, session);
}
void emitOverlayRender(Context& c) {
    Lock lock(c.mutex);
    if (!c.renderer) return;
    auto*      renderer = c.renderer;
    const auto metrics  = c.surface;
    ++c.drawing;
    c.dispatch(lock, [&] { renderer->onRenderOverlay(metrics); });
    --c.drawing;
}
bool runNextTask(Context& c) {
    Lock lock(c.mutex);
    if (c.tasks.empty()) return false;
    finishTask(c, lock, TaskOutcome::Executed);
    return true;
}
bool completeNextFrameCapture(Context& c, bool succeed) {
    Lock lock(c.mutex);
    if (c.captures.empty()) return false;
    finishFrame(c, lock, succeed ? ErrorCode::None : ErrorCode::Failed);
    return true;
}
void emitAudioChunk(Context& c, AudioChunk chunk) {
    Lock lock(c.mutex);
    auto recording = c.active;
    if (!recording || !chunk.format.channels) return;
    recording->frames += chunk.interleavedPcm.size() / chunk.format.channels;
    ++recording->producing;
    c.dispatch(lock, [&] { recording->chunk(std::move(chunk)); });
    --recording->producing;
}
bool completeNextAudioReceipt(Context& c, TaskOutcome outcome) {
    Lock lock(c.mutex);
    return finishAudio(c, lock, outcome);
}
std::vector<std::string> traceSnapshot(Context& c) {
    Lock lock(c.mutex);
    return c.trace;
}
void clearTrace(Context& c) {
    Lock lock(c.mutex);
    c.trace.clear();
    c.replayTrace = {};
}
std::size_t inFlightCallbackCount(Context& c) {
    Lock lock(c.mutex);
    return c.inFlight;
}
std::size_t sentPacketCount(Context& c) {
    Lock lock(c.mutex);
    return c.packets;
}
std::size_t injectedSubChunkCount(Context& c) {
    Lock lock(c.mutex);
    return c.injected;
}
InputAuthorityState lastInputAuthority(Context& c) {
    Lock lock(c.mutex);
    return c.input;
}
std::optional<CameraPose> activeCameraOverride(Context& c) {
    Lock lock(c.mutex);
    return c.overrides.camera;
}
std::optional<WorldEnvironmentState> activeWorldEnvironment(Context& c) {
    Lock lock(c.mutex);
    return c.overrides.environment;
}
std::optional<double> exportClockOverride(Context& c) {
    Lock lock(c.mutex);
    return c.clock;
}
bool exportEcoMode(Context& c) {
    Lock lock(c.mutex);
    return c.eco;
}
std::optional<float> activeMasterGain(Context& c) {
    Lock lock(c.mutex);
    return c.gain;
}
bool forceHideHud(Context& c) {
    Lock lock(c.mutex);
    return c.hideHud;
}
std::vector<std::string> logMessages(Context& c) {
    Lock lock(c.mutex);
    return c.logs;
}
} // namespace fake
} // namespace playback::game
