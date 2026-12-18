#include "playback/game/Audio.h"
#include "playback/game/Client.h"
#include "playback/game/Render.h"
#include "playback/game/View.h"
#include "playback/game/World.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <thread>

namespace playback::game {
namespace {
#ifdef PLAYBACK_MC_VERSION
constexpr char version[] = PLAYBACK_MC_VERSION;
#else
constexpr char version[] = "unknown";
#endif
constexpr char             pendingReason[] = "Windows game boundary binding pending U1.5-U1.8 migration";
constexpr std::size_t      queueLimit      = 256;
std::atomic<std::uint64_t> nextGeneration{1};

Error unavailable(const char* primitive) {
    return makeError(ErrorCode::Unavailable, version, primitive, pendingReason);
}
Error invalid(const char* primitive) {
    return makeError(ErrorCode::InvalidArgument, version, primitive, "Invalid argument");
}
Error busy(const char* primitive) {
    return makeError(ErrorCode::Busy, version, primitive, "Outstanding work or registration");
}
Error closed(const char* primitive) { return makeError(ErrorCode::Rejected, version, primitive, "Admission closed"); }
Error wrongThread(const char* primitive) {
    return makeError(ErrorCode::WrongThread, version, primitive, "Requires owner thread outside callbacks");
}
Error stale(const char* primitive) {
    return makeError(ErrorCode::StaleSession, version, primitive, "World guard mismatch");
}

CapabilitySnapshot measured(std::uint64_t revision) {
    auto               state = [](const char* name) { return CapabilityState{false, version, name, pendingReason}; };
    CapabilitySnapshot s;
    s.revision            = revision;
    s.gameVersion         = version;
    s.clientTick          = state("client.tick");
    s.worldLaunch         = state("world.launch");
    s.dimensionChange     = state("world.dimensionChange");
    s.chunkInjection      = state("world.chunkInjection");
    s.persistentChunks    = state("world.persistentChunks");
    s.worldSnapshot       = state("world.snapshot");
    s.observerPose        = state("view.observerPose");
    s.cameraRoll          = state("view.cameraRoll");
    s.hideParticles       = state("view.hideParticles");
    s.solidSky            = state("view.solidSky");
    s.seekFreeze          = state("view.seekFreeze");
    s.subjectHidden       = state("view.subjectHidden");
    s.entityInterpolation = state("world.entityInterpolation");
    s.observerSkinHud     = state("view.observerSkinHud");
    s.firstPersonHands    = state("view.firstPersonHands");
    s.resourcePacks       = state("system.resourcePacks");
    s.fmodCapture         = state("audio.capture");
    s.exportClock         = state("render.exportClock");
    s.screenPreview       = state("render.screenPreview");
    s.blockRaycast        = state("world.blockRaycast");
    s.packetCapture       = state("client.packetCapture");
    s.packetCodec         = state("client.packetCodec");
    s.packEmbedding       = state("system.packEmbedding");
    s.asyncExport         = state("render.asyncExport");
    return s;
}

bool finitePosition(core::model::Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool validCameraPose(const CameraPose& pose) {
    return pose.valid && finitePosition(pose.position) && std::isfinite(pose.yaw) && std::isfinite(pose.pitch)
        && std::isfinite(pose.roll) && pose.fov > 0 && pose.fov < 180;
}
} // namespace

struct Context {
    struct Task {
        Ticket                           ticket;
        WorldGuard                       guard;
        std::function<void()>            run;
        std::function<void(TaskOutcome)> complete;
    };
    struct Capture {
        Ticket                                   ticket;
        FrameCaptureRequest                      request;
        std::function<void(FrameCaptureReceipt)> complete;
    };
    struct Recording {
        Ticket                            ticket;
        std::function<void(AudioChunk)>   chunk;
        std::function<void(AudioReceipt)> complete;
    };
    struct Pick {
        Ticket                                 ticket;
        std::optional<Result<BlockPickResult>> result;
    };
    template <class T>
    struct Queue {
        std::list<T> items;
        std::size_t  pending{};
        bool         closed{};
    };

    std::mutex                        mutex;
    std::condition_variable           idle;
    const std::thread::id             owner      = std::this_thread::get_id();
    std::uint64_t                     generation = nextGeneration.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t                     sequence{};
    CapabilitySnapshot                capabilities = measured(0);
    SessionState                      session{};
    std::shared_ptr<IngressCallbacks> ingress;
    std::size_t                       inFlight{};
    Queue<Task>                       tasks;
    Queue<Capture>                    captures;
    Queue<Recording>                  receipts;
    std::list<Pick>                   picks;
    std::size_t                       pendingPicks{};
    std::vector<IOverlayRenderer*>    overlays;
    std::vector<std::uint64_t>        ownedPointers;
    std::optional<double>             exportClock;
    std::optional<float>              savedGain;
    bool                              recording{};
    bool                              isolated{};
    bool                              renderReleased{};
    bool                              released{};

    Context() { session.guard.generation = generation; }
    Ticket issue() { return {generation, ++sequence}; }
    bool   settled() const {
        return !tasks.pending && !pendingPicks && !captures.pending && !receipts.pending && !inFlight;
    }
};

namespace {
// Admission and the increment happen under the same lock. Track nested callbacks across contexts.
struct Dispatch {
    static inline thread_local Dispatch* current{};
    Context&                             context;
    Dispatch*                            previous = current;
    std::size_t*                         pending;

    explicit Dispatch(Context& c, std::size_t* count = nullptr) : context(c), pending(count) {
        ++context.inFlight;
        current = this;
    }
    ~Dispatch() {
        current = previous;
        std::lock_guard lock(context.mutex);
        if (pending) --*pending;
        if (--context.inFlight == 0) context.idle.notify_all();
    }
    static bool inside(const Context& c) {
        for (auto* p = current; p; p = p->previous)
            if (&p->context == &c) return true;
        return false;
    }
};

template <class T, class Notify>
Status drain(Context& c, Context::Queue<T>& queue, const char* primitive, Notify notify) {
    if (Dispatch::inside(c)) return wrongThread(primitive);
    std::list<T> batch;
    {
        std::lock_guard lock(c.mutex);
        if (queue.pending != queue.items.size()) return busy(primitive);
        queue.closed = true;
        batch.splice(batch.end(), queue.items);
    }
    while (!batch.empty()) {
        std::unique_lock lock(c.mutex);
        Dispatch         dispatch(c, &queue.pending);
        lock.unlock();
        notify(batch.front());
        batch.pop_front();
    }
    return okStatus();
}

Error guarded(Context& c, WorldGuard guard, const char* primitive, bool valid = true) {
    std::lock_guard lock(c.mutex);
    if (guard != c.session.guard) return stale(primitive);
    if (!valid) return invalid(primitive);
    return unavailable(primitive);
}
} // namespace

Context& activeContext() {
    static Context* const active = new Context{};
    return *active;
}
Context* createContext() {
    try {
        auto* context     = new Context{};
        context->isolated = true;
        return context;
    } catch (...) {
        return nullptr;
    }
}
void destroyContext(Context* context) {
    if (context && context->isolated && context->owner == std::this_thread::get_id() && system::isSettled(*context))
        delete context;
}

namespace system {
Result<StoragePaths> storagePaths(Context&) { return unavailable("system.storagePaths"); }
std::int64_t         steadyNowNs(Context&) {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
std::int64_t wallNowMs(Context&) {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}
void log(Context&, LogLevel level, std::string_view message) {
    constexpr const char* labels[]  = {"trace", "debug", "info", "warn", "error"};
    const auto            index     = static_cast<unsigned>(level);
    std::string           line      = "[";
    line                           += index < std::size(labels) ? labels[index] : "unknown";
    line                           += "] ";
    line.append(message).push_back('\n');
    std::fwrite(line.data(), 1, line.size(), stderr);
}
std::string                            gameVersion(Context&) { return version; }
std::int32_t                           protocolVersion(Context&) { return 0; }
std::string                            platformName(Context&) { return "windows"; }
std::string                            activeLocale(Context&) { return "en_US"; }
bool                                   isTouchPrimary(Context&) { return false; }
Result<std::vector<ResourcePackEntry>> activeResourcePacks(Context&) { return unavailable("system.resourcePacks"); }
Result<ResourcePackMountReport>        mountResourcePacks(Context&, const std::vector<ResourcePackEntry>& packs) {
    for (const auto& pack : packs)
        if (pack.uuid.empty() || pack.version.empty() || pack.path.empty()) return invalid("system.resourcePacks");
    return unavailable("system.resourcePacks");
}
Status unmountResourcePacks(Context&) { return unavailable("system.resourcePacks"); }

Status beginRecordingPackCapture(Context&, std::string_view stagingDir) {
    if (stagingDir.empty()) return invalid("system.beginRecordingPackCapture");
    return unavailable("system.beginRecordingPackCapture");
}
Status
observeRecordingPackConfigPackets(Context&, const std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>>&) {
    return unavailable("system.observeRecordingPackConfigPackets");
}
Status cancelRecordingPackCapture(Context&, bool) { return unavailable("system.cancelRecordingPackCapture"); }
Result<PackExportOutput> takeRecordingPackExport(Context&) { return unavailable("system.takeRecordingPackExport"); }

Result<Ticket> postToGameThread(
    Context&                         c,
    WorldGuard                       guard,
    std::function<void()>            task,
    std::function<void(TaskOutcome)> completion
) {
    constexpr auto name = "system.postToGameThread";
    if (!task || !completion) return invalid(name);
    std::list<Context::Task> evicted;
    std::unique_lock         lock(c.mutex);
    auto&                    queue = c.tasks;
    if (guard != c.session.guard) return stale(name);
    if (queue.closed || c.released) return closed(name);
    // A producer cannot deliver a game-thread eviction from another thread.
    if (queue.items.size() >= queueLimit && std::this_thread::get_id() != c.owner) return busy(name);
    const Ticket ticket = c.issue();
    queue.items.emplace_back(ticket, guard, std::move(task), std::move(completion));
    ++queue.pending;
    if (queue.items.size() > queueLimit) {
        evicted.splice(evicted.end(), queue.items, queue.items.begin());
        Dispatch dispatch(c, &queue.pending);
        lock.unlock();
        evicted.front().complete(TaskOutcome::Evicted);
        evicted.clear();
    }
    return ticket;
}
std::size_t pendingTaskCount(Context& c) {
    std::lock_guard lock(c.mutex);
    return c.tasks.pending;
}
Status drainTasks(Context& c) {
    if (std::this_thread::get_id() != c.owner || Dispatch::inside(c)) return wrongThread("system.drainTasks");
    std::list<Context::Pick> cancelled;
    {
        std::lock_guard lock(c.mutex);
        c.tasks.closed = true;
        for (auto it = c.picks.begin(); it != c.picks.end();) {
            auto pick = it++;
            if (!pick->result) cancelled.splice(cancelled.end(), c.picks, pick);
        }
    }
    for (auto& pick : cancelled)
        pick.result = makeError(ErrorCode::Cancelled, version, "world.blockRaycast", "Shutdown");
    {
        std::lock_guard lock(c.mutex);
        c.pendingPicks -= cancelled.size();
        c.picks.splice(c.picks.end(), cancelled);
    }
    return drain(c, c.tasks, "system.drainTasks", [](Context::Task& task) { task.complete(TaskOutcome::Shutdown); });
}
bool isSettled(Context& c) {
    std::lock_guard lock(c.mutex);
    return c.settled();
}
} // namespace system

namespace client {
Status probeStartup(Context& c) {
    std::unique_lock lock(c.mutex);
    if (!c.released) {
        lock.unlock();
        return refreshCapabilities(c, RefreshReason::Startup);
    }
    if (!c.settled()) return busy("client.probeStartup");
    // Release already detached ingress and cleared the session and completed picks.
    c.capabilities             = measured(c.capabilities.revision + 1);
    c.generation               = nextGeneration.fetch_add(1, std::memory_order_relaxed);
    c.session.guard.generation = c.generation;
    c.sequence                 = 0;
    c.tasks.closed = c.captures.closed = c.receipts.closed = false;
    c.renderReleased = c.released = false;
    return okStatus();
}
CapabilitySnapshot capabilitySnapshot(Context& c) {
    std::lock_guard lock(c.mutex);
    return c.capabilities;
}
Status refreshCapabilities(Context& c, RefreshReason reason) {
    if (reason > RefreshReason::Manual) return invalid("client.refreshCapabilities");
    std::unique_lock lock(c.mutex);
    if (c.released) return closed("client.refreshCapabilities");
    if (reason == RefreshReason::Startup && c.capabilities.revision) return okStatus();
    auto snapshot  = measured(c.capabilities.revision + 1);
    c.capabilities = snapshot;
    if (c.ingress && c.ingress->onCapabilitiesChanged) {
        Dispatch dispatch(c);
        auto     callbacks = c.ingress;
        lock.unlock();
        callbacks->onCapabilitiesChanged(snapshot);
    }
    return okStatus();
}
SessionState sessionState(Context& c) {
    std::lock_guard lock(c.mutex);
    return c.session;
}
Status setPacketCaptureEnabled(Context&, bool) { return unavailable("client.setPacketCaptureEnabled"); }
Status setCapturePaused(Context&, bool) { return unavailable("client.setCapturePaused"); }
Status setReplayIsolation(Context&, bool) { return unavailable("client.setReplayIsolation"); }
Status installIngress(Context& c, IngressCallbacks callbacks) {
    auto            target = std::make_shared<IngressCallbacks>(std::move(callbacks));
    std::lock_guard lock(c.mutex);
    if (c.released) return closed("client.installIngress");
    if (c.ingress) return busy("client.installIngress");
    c.ingress = std::move(target);
    return okStatus();
}
Status detachIngress(Context& c) {
    std::shared_ptr<IngressCallbacks> old;
    std::lock_guard                   lock(c.mutex);
    old.swap(c.ingress);
    return okStatus();
}
Status quiesceCallbacks(Context& c) {
    if (Dispatch::inside(c)) return wrongThread("client.quiesceCallbacks");
    std::unique_lock lock(c.mutex);
    c.idle.wait(lock, [&] { return !c.inFlight; });
    return okStatus();
}
Status sendPacketToClient(Context& c, WorldGuard guard, std::uint32_t, const std::uint8_t* data, std::size_t size) {
    return guarded(c, guard, "client.sendPacketToClient", data && size);
}
Status releaseResources(Context& c) {
    if (std::this_thread::get_id() != c.owner) return wrongThread("client.releaseResources");
    std::lock_guard lock(c.mutex);
    if (!c.settled() || c.ingress || !c.overlays.empty() || c.savedGain || c.exportClock)
        return busy("client.releaseResources");
    c.released     = true;
    c.tasks.closed = c.captures.closed = c.receipts.closed = true;
    c.picks.clear();
    c.ownedPointers.clear();
    c.session = {};
    return okStatus();
}
} // namespace client

namespace world {
Status beginRecordingSession(Context&, const RecordingSessionInfo& session) {
    if (!session.sessionId) return invalid("world.beginRecordingSession");
    return unavailable("world.beginRecordingSession");
}
Status endRecordingSession(Context&, RecordingStopKind kind) {
    if (kind > RecordingStopKind::Discarded) return invalid("world.endRecordingSession");
    return unavailable("world.endRecordingSession");
}
Result<std::optional<SerializedPacketData>> synthesizeItemRegistryPacket(Context& c, WorldGuard guard) {
    return guarded(c, guard, "world.synthesizeItemRegistryPacket");
}
Result<WorldSnapshotStepResult>
stepInitialWorldSnapshot(Context& c, WorldGuard guard, const WorldSnapshotStepRequest& request) {
    return guarded(c, guard, "world.stepInitialWorldSnapshot", request.dimensionId == guard.dimensionId);
}
Status beginRotationWorldSnapshot(Context& c, WorldGuard guard, const WorldSnapshotStepRequest& request) {
    return guarded(c, guard, "world.beginRotationWorldSnapshot", request.dimensionId == guard.dimensionId);
}
Result<WorldSnapshotStepResult>
stepRotationWorldSnapshot(Context& c, WorldGuard guard, const WorldSnapshotStepRequest& request, bool) {
    return guarded(c, guard, "world.stepRotationWorldSnapshot", request.dimensionId == guard.dimensionId);
}
Status discardRotationWorldSnapshot(Context&) { return unavailable("world.discardRotationWorldSnapshot"); }
Status notifySnapshotCommitted(Context&, const WorldSnapshotStepResult&) {
    return unavailable("world.notifySnapshotCommitted");
}
Status releaseSnapshotWorkers(Context&) { return unavailable("world.releaseSnapshotWorkers"); }
Status markSnapshotColumnsDirty(Context&, std::uint16_t, std::string_view) {
    return unavailable("world.markSnapshotColumnsDirty");
}
Status invalidateSnapshotCache(Context&) { return unavailable("world.invalidateSnapshotCache"); }
Status notifyWorldSessionChanged(Context&, std::uint64_t) { return unavailable("world.notifyWorldSessionChanged"); }
Status notifyDimensionChanged(Context&, std::int32_t, std::int32_t) {
    return unavailable("world.notifyDimensionChanged");
}
Result<TerrainCaptureOutput>
handleTerrainCapturePacket(Context&, std::uint16_t, std::string_view, std::optional<std::int32_t>) {
    return unavailable("world.handleTerrainCapturePacket");
}
Result<TerrainCaptureOutput> drainReconstructedTerrain(Context&) {
    return unavailable("world.drainReconstructedTerrain");
}
Status stageTerrainDimensionTransition(Context&, std::int32_t) {
    return unavailable("world.stageTerrainDimensionTransition");
}
Status abortTerrainDimensionStaging(Context&) { return unavailable("world.abortTerrainDimensionStaging"); }
Status commitTerrainDimensionTransition(Context&, std::int32_t) {
    return unavailable("world.commitTerrainDimensionTransition");
}
Status clearTerrainCapture(Context&) { return unavailable("world.clearTerrainCapture"); }
Status observePacketForEntityUpdates(
    Context&,
    std::uint16_t,
    std::string_view,
    std::int32_t,
    const LocalPlayerRemapData&,
    std::optional<std::int32_t>
) {
    return unavailable("world.observePacketForEntityUpdates");
}
Status promoteStagedEntityUpdates(Context&, std::int32_t) { return unavailable("world.promoteStagedEntityUpdates"); }
Status discardStagedEntityUpdates(Context&, std::optional<std::int32_t>) {
    return unavailable("world.discardStagedEntityUpdates");
}
Status clearEntitySamplingCaches(Context&) { return unavailable("world.clearEntitySamplingCaches"); }
Result<RecordingTickDeltaData> drainPersistentEntityUpdates(Context&) {
    return unavailable("world.drainPersistentEntityUpdates");
}
Result<RecordingTickDeltaData>
collectLiveEntityDelta(Context& c, WorldGuard guard, const ActorPoseSample*, const LocalPlayerRemapData&) {
    return guarded(c, guard, "world.collectLiveEntityDelta");
}

Status launchReplayWorld(Context&, const LaunchWorldRequest& request) {
    if (request.worldName.empty() || request.levelId.empty()) return invalid("world.launch");
    return unavailable("world.launch");
}
Status leaveReplayWorld(Context& c, WorldGuard guard) { return guarded(c, guard, "world.leave"); }
Status changeDimension(Context& c, WorldGuard guard, const DimensionChangeRequest& request) {
    return guarded(c, guard, "world.dimensionChange", finitePosition(request.spawnPos));
}
Status injectSubChunk(Context& c, WorldGuard guard, const SubChunkPayload& payload) {
    return guarded(
        c,
        guard,
        "world.chunkInjection",
        payload.dimensionId == guard.dimensionId && !payload.serializedBytes.empty()
    );
}
Status notifySubChunkRequestManager(Context& c, WorldGuard guard, std::int32_t, std::int32_t, std::int8_t) {
    return guarded(c, guard, "world.notifySubChunkRequestManager");
}
Status markChunkDirty(Context& c, WorldGuard guard, std::int32_t, std::int32_t) {
    return guarded(c, guard, "world.markChunkDirty");
}
Result<LiveWorldSnapshot> captureLiveWorldSnapshot(Context& c, WorldGuard guard) {
    return guarded(c, guard, "world.snapshot");
}
Result<std::vector<LiveActorSnapshot>> enumerateLiveActors(Context& c, WorldGuard guard) {
    return guarded(c, guard, "world.enumerateLiveActors");
}
Status resetEntityInterpolation(Context& c, WorldGuard guard, std::uint64_t runtimeId) {
    return guarded(c, guard, "world.entityInterpolation", runtimeId != 0);
}
Result<Ticket> requestBlockPick(Context& c, WorldGuard guard, core::model::Vec3 start, core::model::Vec3 end) {
    return guarded(
        c,
        guard,
        "world.blockRaycast",
        finitePosition(start) && finitePosition(end) && (start.x != end.x || start.y != end.y || start.z != end.z)
    );
}
Result<BlockPickResult> pollBlockPickResult(Context& c, Ticket ticket) {
    std::lock_guard lock(c.mutex);
    if (!ticket.sequence || ticket.generation != c.generation) return invalid("world.blockRaycast");
    for (auto it = c.picks.begin(); it != c.picks.end(); ++it) {
        if (it->ticket.sequence != ticket.sequence) continue;
        if (!it->result) return busy("world.blockRaycast");
        auto result = std::move(*it->result);
        c.picks.erase(it);
        return result;
    }
    return invalid("world.blockRaycast");
}
Status writePersistentChunk(Context& c, WorldGuard guard, const SubChunkPayload& payload) {
    return guarded(
        c,
        guard,
        "world.persistentChunks",
        payload.dimensionId == guard.dimensionId && !payload.serializedBytes.empty()
    );
}
Result<SubChunkPayload> readPersistentChunk(Context& c, WorldGuard guard, std::int32_t, std::int32_t, std::int8_t) {
    return guarded(c, guard, "world.persistentChunks");
}
} // namespace world

namespace view {
Status setCameraOverride(Context& c, WorldGuard guard, const CameraPose& pose) {
    return guarded(c, guard, "view.observerPose", validCameraPose(pose));
}
Status             clearCameraOverride(Context& c, WorldGuard guard) { return guarded(c, guard, "view.observerPose"); }
Result<CameraPose> liveCameraPose(Context& c, WorldGuard guard) { return guarded(c, guard, "view.observerPose"); }
Result<ViewRotation> readLocalViewRotation(Context& c, WorldGuard guard) {
    return guarded(c, guard, "view.readLocalViewRotation");
}
int localViewSampleRate(Context&) { return 0; }
Result<std::optional<RecordingCameraSample>>
captureRecordingCameraSample(Context& c, WorldGuard guard, const CameraPose* pinnedPose) {
    return guarded(c, guard, "view.captureRecordingCameraSample", !pinnedPose || validCameraPose(*pinnedPose));
}
Status resetRecordingCameraSampleCache(Context&) { return unavailable("view.resetRecordingCameraSampleCache"); }
Status resetMovementCorrection(Context& c, WorldGuard guard) {
    return guarded(c, guard, "view.resetMovementCorrection");
}
Status setInputAuthority(Context&, const InputAuthorityState& state) {
    auto valid = [](const ScreenRect& r) {
        return std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.width) && std::isfinite(r.height)
            && r.width >= 0 && r.height >= 0;
    };
    if (state.cameraMode > CameraMode::ExportDriven || !std::ranges::all_of(state.uiHitRects, valid)
        || !std::ranges::all_of(state.passthroughExclusions, valid))
        return invalid("view.inputAuthority");
    return unavailable("view.inputAuthority");
}
Status releaseInputForFocusLoss(Context& c) {
    std::lock_guard lock(c.mutex);
    c.ownedPointers.clear();
    return okStatus();
}
Status setForceHideHud(Context&, bool) { return unavailable("view.forceHideHud"); }
Status setSceneVisibility(Context& c, WorldGuard guard, const core::model::SceneVisibility& visibility) {
    const auto& keys = visibility.hiddenEntities;
    return guarded(
        c,
        guard,
        "view.sceneVisibility",
        std::ranges::is_sorted(keys) && std::ranges::adjacent_find(keys) == keys.end()
    );
}
Status setSubjectHidden(Context& c, WorldGuard guard, std::uint64_t runtimeId, bool) {
    return guarded(c, guard, "view.subjectHidden", runtimeId != 0);
}
Status setObserverSkinAndHud(Context& c, WorldGuard guard, const SubjectSkinHudState& state) {
    return guarded(
        c,
        guard,
        "view.observerSkinHud",
        state.followedRuntimeId || (!state.mirrorSkin && !state.mirrorHud)
    );
}
Status setFirstPersonHandsVisible(Context& c, WorldGuard guard, bool) {
    return guarded(c, guard, "view.firstPersonHands");
}
Status applyWorldEnvironment(Context& c, WorldGuard guard, const WorldEnvironmentState& state) {
    auto valid = [](std::optional<float> value) { return !value || (*value >= 0 && *value <= 1); };
    return guarded(
        c,
        guard,
        "view.worldEnvironment",
        valid(state.rainLevel) && valid(state.lightningLevel)
            && (!state.solidSkyColor || finitePosition(*state.solidSkyColor))
    );
}
Status restoreWorldEnvironment(Context& c, WorldGuard guard) { return guarded(c, guard, "view.worldEnvironment"); }
} // namespace view

namespace render {
Result<SurfaceMetrics> surfaceMetrics(Context&) { return unavailable("render.surfaceMetrics"); }
Status                 registerOverlayRenderer(Context& c, IOverlayRenderer& renderer) {
    std::lock_guard lock(c.mutex);
    if (c.released || c.renderReleased) return closed("render.registerOverlayRenderer");
    if (std::ranges::find(c.overlays, &renderer) != c.overlays.end()) return busy("render.registerOverlayRenderer");
    c.overlays.push_back(&renderer);
    return okStatus();
}
Status unregisterOverlayRenderer(Context& c, IOverlayRenderer& renderer) {
    std::lock_guard lock(c.mutex);
    std::erase(c.overlays, &renderer);
    return okStatus();
}
Result<Ticket>
requestFrameCapture(Context& c, FrameCaptureRequest request, std::function<void(FrameCaptureReceipt)> completion) {
    constexpr auto name = "render.requestFrameCapture";
    if (!completion || !request.targetWidth || !request.targetHeight
        || std::uint64_t{request.targetWidth} * request.targetHeight > SIZE_MAX / 4)
        return invalid(name);
    std::lock_guard lock(c.mutex);
    if (c.captures.closed) return closed(name);
    if (c.captures.pending >= queueLimit) return busy(name);
    const Ticket ticket = c.issue();
    c.captures.items.emplace_back(ticket, request, std::move(completion));
    ++c.captures.pending;
    return ticket;
}
std::size_t pendingCaptureCount(Context& c) {
    std::lock_guard lock(c.mutex);
    return c.captures.pending;
}
Status drainCaptures(Context& c) {
    return drain(c, c.captures, "render.drainCaptures", [](Context::Capture& capture) {
        FrameCaptureReceipt receipt;
        receipt.ticket     = capture.ticket;
        receipt.frameIndex = capture.request.frameIndex;
        receipt.error      = makeError(ErrorCode::Cancelled, version, "render.requestFrameCapture", "Shutdown");
        capture.complete(std::move(receipt));
    });
}
Status setExportClockOverride(Context&, double frameSeconds) {
    if (!std::isfinite(frameSeconds) || frameSeconds <= 0) return invalid("render.exportClock");
    return unavailable("render.exportClock");
}
Status clearExportClockOverride(Context& c) {
    std::lock_guard lock(c.mutex);
    c.exportClock.reset();
    return okStatus();
}
Status setExportEcoMode(Context&, bool) { return unavailable("render.exportEcoMode"); }
Status releaseRenderResources(Context& c) {
    std::lock_guard lock(c.mutex);
    if (c.captures.pending || !c.overlays.empty() || c.exportClock) return busy("render.releaseRenderResources");
    c.renderReleased = c.captures.closed = true;
    return okStatus();
}
} // namespace render

namespace audio {
Result<Ticket>
startCapture(Context& c, std::function<void(AudioChunk)> onChunk, std::function<void(AudioReceipt)> completion) {
    constexpr auto name = "audio.capture";
    if (!onChunk || !completion) return invalid(name);
    std::lock_guard lock(c.mutex);
    if (c.receipts.closed) return closed(name);
    if (c.recording || c.receipts.pending >= queueLimit) return busy(name);
    const Ticket ticket = c.issue();
    c.receipts.items.emplace_back(ticket, std::move(onChunk), std::move(completion));
    ++c.receipts.pending;
    c.recording = true;
    return ticket;
}
Status stopCapture(Context& c) {
    std::lock_guard lock(c.mutex);
    c.recording = false;
    return okStatus();
}
Status setMasterGain(Context&, float linearGain) {
    if (!std::isfinite(linearGain) || linearGain < 0) return invalid("audio.masterGain");
    return unavailable("audio.masterGain");
}
Status flushGainRelease(Context& c) {
    std::lock_guard lock(c.mutex);
    if (c.savedGain) return unavailable("audio.masterGain");
    return okStatus();
}
std::size_t pendingReceiptCount(Context& c) {
    std::lock_guard lock(c.mutex);
    return c.receipts.pending;
}
Status drainReceipts(Context& c) {
    if (Dispatch::inside(c)) return wrongThread("audio.drainReceipts");
    {
        std::lock_guard lock(c.mutex);
        if (c.recording) return busy("audio.drainReceipts");
        c.receipts.closed = true;
    }
    return drain(c, c.receipts, "audio.drainReceipts", [](Context::Recording& recording) {
        recording.complete({recording.ticket, TaskOutcome::Shutdown, 0, unavailable("audio.capture")});
    });
}
Status releaseAudioResources(Context& c) {
    std::lock_guard lock(c.mutex);
    if (c.receipts.pending || c.recording || c.savedGain) return busy("audio.releaseAudioResources");
    c.receipts.closed = true;
    return okStatus();
}
} // namespace audio
} // namespace playback::game
