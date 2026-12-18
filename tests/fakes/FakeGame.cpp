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
    std::optional<double>                            clock;
    bool                                             eco{};
    std::optional<float>                             gain;
    std::shared_ptr<Recording>                       active;
    std::deque<std::shared_ptr<Recording>>           recordings;
    std::size_t                                      receiptCount{};
    bool                                             resetting{};

    State() {
        session.guard.generation = generation;
        caps.gameVersion         = version;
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
    void changeSession(const SessionState& next) {
        if (session.guard != next.guard) {
            overrides = {};
            while (!picks.empty()) finishPick(error(ErrorCode::Cancelled, "requestBlockPick", "world changed"));
        }
        session = next;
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

template <class Arg>
void emit(Context& c, Lock& lock, std::function<void(const Arg&)> IngressCallbacks::* member, const Arg& arg) {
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
    c.trace.emplace_back(__func__);
    c.packs.clear();
    c.partialMount = false;
    return refresh(c, lock);
}
Result<Ticket> postToGameThread(
    Context&                         c,
    WorldGuard                       guard,
    std::function<void()>            task,
    std::function<void(TaskOutcome)> completion
) {
    Lock lock(c.mutex);
    if (!task || !completion) return c.error(ErrorCode::InvalidArgument, __func__, "missing callback");
    if (c.resetting) return c.error(ErrorCode::Rejected, __func__, "reset in progress");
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
    if (c.ingress || c.resetting) return c.error(ErrorCode::Busy, __func__, "ingress unavailable");
    if (!callbacks.onClientTick && !callbacks.onPacket && !callbacks.onSessionChanged
        && !callbacks.onCapabilitiesChanged)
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
Status sendPacketToClient(Context& c, WorldGuard guard, std::uint32_t, const std::uint8_t* data, std::size_t size) {
    Lock lock(c.mutex);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!data && size) return c.error(ErrorCode::InvalidArgument, __func__, "missing bytes");
    ++c.packets;
    return okStatus();
}
Status releaseResources(Context& c) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (!c.settled() || c.ingress) return c.error(ErrorCode::Busy, __func__, "context still active");
    c.overrides = {};
    c.input     = {};
    c.hideHud   = false;
    c.packs.clear();
    c.partialMount = false;
    return okStatus();
}
} // namespace client

namespace world {
Status launchReplayWorld(Context& c, const LaunchWorldRequest& request) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (!c.caps.worldLaunch.available) return c.unavailable(c.caps.worldLaunch, __func__);
    if (c.partialMount) return c.error(ErrorCode::Rejected, __func__, "incomplete resource packs");
    if (request.usePersistentChunks && (!c.caps.persistentChunks.available || !c.codec))
        return c.unavailable(c.caps.persistentChunks, __func__);
    return okStatus();
}
Status leaveReplayWorld(Context& c, WorldGuard guard) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (guard != c.session.guard) return c.stale(__func__);
    SessionState next;
    next.guard = {c.generation, guard.sessionId + 1, 0};
    c.changeSession(next);
    return okStatus();
}
Status changeDimension(Context& c, WorldGuard guard, const DimensionChangeRequest&) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (guard != c.session.guard) return c.stale(__func__);
    if (!c.caps.dimensionChange.available) return c.unavailable(c.caps.dimensionChange, __func__);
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
    if (c.resetting) return c.error(ErrorCode::Rejected, __func__, "reset in progress");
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
Status setCameraOverride(Context& c, WorldGuard guard, const CameraPose& pose) {
    Lock lock(c.mutex);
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
Result<Ticket>
requestFrameCapture(Context& c, FrameCaptureRequest request, std::function<void(FrameCaptureReceipt)> completion) {
    Lock lock(c.mutex);
    if (!completion) return c.error(ErrorCode::InvalidArgument, __func__, "missing callback");
    if (c.resetting) return c.error(ErrorCode::Rejected, __func__, "reset in progress");
    if (!c.caps.screenPreview.available) return c.unavailable(c.caps.screenPreview, __func__);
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
Result<Ticket>
startCapture(Context& c, std::function<void(AudioChunk)> chunk, std::function<void(AudioReceipt)> completion) {
    Lock lock(c.mutex);
    c.trace.emplace_back(__func__);
    if (!chunk || !completion) return c.error(ErrorCode::InvalidArgument, __func__, "missing callback");
    if (!c.caps.fmodCapture.available) return c.unavailable(c.caps.fmodCapture, __func__);
    if (c.active || c.resetting) return c.error(ErrorCode::Busy, __func__, "capture unavailable");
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
    c.caps = std::move(caps);
}
void setAllCapabilitiesAvailable(Context& c, bool enabled, std::string reason) {
    Lock lock(c.mutex);
    if (!enabled && reason.empty()) reason = "disabled";
    auto& caps       = c.caps;
    caps.gameVersion = c.version;
    auto set         = [&](CapabilityState& cap, const char* name) { cap = {enabled, c.version, name, reason}; };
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
}
void setMaxPendingTasks(Context& c, std::size_t n) {
    Lock lock(c.mutex);
    c.maxTasks = n;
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
    c.changeSession(session);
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
void emitClientTick(Context& c, const TickSample& tick) {
    Lock lock(c.mutex);
    emit(c, lock, &IngressCallbacks::onClientTick, tick);
}
void emitPacket(Context& c, const PacketView& packet) {
    Lock lock(c.mutex);
    emit(c, lock, &IngressCallbacks::onPacket, packet);
}
void emitSessionChanged(Context& c, const SessionState& session) {
    Lock lock(c.mutex);
    if (!c.ingress) return;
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
