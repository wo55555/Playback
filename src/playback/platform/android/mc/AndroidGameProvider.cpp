#include "playback/game/Audio.h"
#include "playback/game/Client.h"
#include "playback/game/Render.h"
#include "playback/game/System.h"
#include "playback/game/View.h"
#include "playback/game/World.h"
#include "playback/platform/android/mc/AndroidCapabilityProbe.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include "playback/audio/ExportAudioCapture.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <type_traits>
#include <unordered_set>

#if defined(__ANDROID__)
#include <android/log.h>
#endif

namespace playback::game {
namespace {

namespace mc = playback::platform::android::mc;

#if defined(PLAYBACK_MC_VERSION)
constexpr char Version[] = PLAYBACK_MC_VERSION;
#else
constexpr char Version[] = "unknown";
#endif
constexpr char Pending[] = "Android game boundary binding pending U1.4-U1.7 migration";

Error failure(ErrorCode code, const char* primitive, const char* reason) {
    return makeError(code, Version, primitive, reason);
}

Error unavailable(const char* primitive) { return failure(ErrorCode::Unavailable, primitive, Pending); }

mc::AndroidStartupProbeInput measureCapabilities(RefreshReason reason) {
    mc::AndroidStartupProbeInput input;
    input.reason      = reason;
    input.gameVersion = Version;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    input.preloaderBackendAvailable = true;
    const auto& rt                  = platform::android::AndroidGameRuntime::instance();
    const auto  st                  = rt.status();
    const auto& anchors             = rt.anchors();
    input.majorLine                 = anchors.majorLine;
    input.buildIdHex                = anchors.buildIdHex;

    input.initialized           = rt.isInitialized();
    input.stopping              = rt.isStopping();
    input.anchorsResolved       = st.anchorsResolved;
    input.hasClientInstance     = st.hasClient;
    input.hasScreenModel        = st.hasScreenModel;
    input.eglReady              = platform::android::AndroidEglOverlay::instance().isEglReady();
    input.resourcePackRepoReady = st.resourcePackRepoReady;
    input.fmodMixerAvailable    = playback::audio::exportcap::isAvailable();
    input.packetCaptureReady    = rt.isPacketCaptureReady();
    input.packetCodecReady      = rt.isPacketCodecReady();
    input.packEmbeddingReady    = rt.isPackEmbeddingReady();
    input.asyncExportReady      = false; // No detached export pipeline yet.

    input.hasClientTickAnchors       = anchors.ciUpdateVa != 0 && anchors.levelTickVa != 0;
    input.hasWorldLaunchAnchors      = anchors.hasWorldLaunchHooks();
    input.hasDimensionChangeAnchors  = anchors.hasDimensionTeleportHooks() && anchors.hasDimensionAckHooks();
    input.hasSubChunkDirectAnchors   = anchors.hasSubChunkDirectHooks();
    input.hasCoreCameraAnchors       = anchors.hasCoreCameraHooks();
    input.hasSolidSkyAnchors         = anchors.hasSolidSkyHooks();
    input.hasSeekFreezeAnchors       = anchors.hasSeekFreezeHooks();
    input.hasEntityRenderAnchors     = anchors.hasEntityRenderHooks();
    input.hasResourcePackRepoAnchors = anchors.hasResourcePackRepoHooks();
    input.hasFmodCaptureAnchors      = anchors.hasFullFmodExportHooks();
    input.hasExportClockAnchors      = anchors.hasExportFrameHooks();
    input.hasScreenPreviewAnchors    = anchors.hasScreenPreviewHooks();
    input.hasBlockRaycastAnchors     = anchors.hasBlockRaycastHooks();
    input.hasPacketCaptureAnchors    = anchors.hasPacketHooks();
    input.hasPacketCodecAnchors      = anchors.packets.hasAllPacketLayouts() && anchors.vtableBinaryStream != 0
                               && anchors.vtableReadOnlyBinaryStream != 0 && anchors.packetGetIdSlot >= 0
                               && anchors.packetReadSlot >= 0 && anchors.packetWriteSlot >= 0
                               && anchors.mcPacketsCreatePacketVa != 0;
    input.hasPackEmbeddingAnchors = anchors.hasResourcePackRepoHooks();

    input.updateHooked        = st.updateHooked;
    input.levelTickHooked     = st.levelTickHooked;
    input.serverSubTickHooked = st.serverSubTickHooked;
    input.loopbackSendHooked  = st.packetHooked;
    // World launch dispatches through update; session objects are checked separately.
    input.worldLaunchHooksInstalled  = st.updateHooked && input.hasWorldLaunchAnchors;
    input.cameraPosHooked            = rt.isCameraRenderInstalled();
    input.fovHooked                  = input.cameraPosHooked;
    input.solidSkyHooked             = rt.isSolidSkyHooked();
    input.seekFreezeHooked           = rt.isSeekFreezeHooked();
    input.entityRenderHooksInstalled = rt.isEntityRenderHooksInstalled();
    input.containerKeepOpenAvailable = rt.isContainerKeepOpenAvailable();
    input.fmodHooksInstalled         = st.fmodNrtHooked;
    input.exportClockHooksInstalled  = rt.isExportClockHooksInstalled();
    input.mcUpdateGraphicsHooked     = rt.isMcUpdateGraphicsHooked();
#else
    input.preloaderBackendAvailable = false;
#endif
    // No game primitive below dispatches to the runtime yet. Keep all bindings false.
    return input;
}

CapabilityState pending(const char* primitive) { return {false, Version, primitive, Pending}; }

CapabilitySnapshot snapshot(std::uint64_t revision) {
    return {
        .revision            = revision,
        .gameVersion         = Version,
        .clientTick          = pending("clientTick"),
        .worldLaunch         = pending("launchReplayWorld"),
        .dimensionChange     = pending("changeDimension"),
        .chunkInjection      = pending("injectSubChunk"),
        .persistentChunks    = pending("writePersistentChunk"),
        .worldSnapshot       = pending("captureLiveWorldSnapshot"),
        .observerPose        = pending("setCameraOverride"),
        .cameraRoll          = pending("cameraRoll"),
        .hideParticles       = pending("hideParticles"),
        .solidSky            = pending("solidSky"),
        .seekFreeze          = pending("seekFreeze"),
        .subjectHidden       = pending("setSubjectHidden"),
        .entityInterpolation = pending("resetEntityInterpolation"),
        .observerSkinHud     = pending("setObserverSkinAndHud"),
        .firstPersonHands    = pending("setFirstPersonHandsVisible"),
        .resourcePacks       = pending("mountResourcePacks"),
        .fmodCapture         = pending("startCapture"),
        .exportClock         = pending("setExportClockOverride"),
        .screenPreview       = pending("requestFrameCapture"),
        .blockRaycast        = pending("requestBlockPick"),
        .packetCapture       = pending("packetCapture"),
        .packetCodec         = pending("packetCodec"),
        .packEmbedding       = pending("packEmbedding"),
        .asyncExport         = pending("asyncExport"),
    };
}

std::uint64_t nextGeneration() {
    static std::atomic<std::uint64_t> generation{1};
    return generation.fetch_add(1, std::memory_order_relaxed);
}

struct GameTask {
    WorldGuard                       guard;
    std::function<void()>            run;
    std::function<void(TaskOutcome)> complete;
};

struct Capture {
    FrameCaptureRequest                      request;
    std::function<void(FrameCaptureReceipt)> complete;
};

struct Recording {
    std::function<void(AudioChunk)>   chunk;
    std::function<void(AudioReceipt)> complete;
};

template <class Work>
struct Queue {
    std::deque<std::pair<Ticket, Work>> entries;
    std::size_t                         pending{0};
    bool                                closed{false};
    bool                                draining{false};
};

// Nested dispatch can re-enter a different context before returning to this one.
struct CallbackScope {
    inline static thread_local CallbackScope* current = nullptr;
    Context&                                  context;
    CallbackScope*                            previous{current};

    explicit CallbackScope(Context& ctx) : context(ctx) { current = this; }
    ~CallbackScope() { current = previous; }

    static bool contains(Context& ctx) {
        for (auto* scope = current; scope; scope = scope->previous) {
            if (&scope->context == &ctx) return true;
        }
        return false;
    }
};

} // namespace

struct Context {
    std::mutex                            mutex;
    std::condition_variable               idle;
    std::uint64_t                         generation{nextGeneration()};
    std::uint64_t                         sequence{0};
    CapabilitySnapshot                    capabilities{snapshot(0)};
    std::size_t                           availableCount{0};
    SessionState                          session{};
    std::shared_ptr<IngressCallbacks>     ingress;
    std::size_t                           inFlight{0};
    Queue<GameTask>                       tasks;
    Queue<Capture>                        captures;
    Queue<Recording>                      receipts;
    std::unordered_set<IOverlayRenderer*> overlays;
    bool                                  recording{false};
    bool                                  renderReleased{false};
    bool                                  released{false};
};

namespace {

// Caller holds the context mutex. Reject overflow synchronously so a producer never
// has to dispatch a displaced callback on the wrong thread.
template <class Work>
Result<Ticket> enqueue(Context& ctx, Queue<Work>& queue, Work&& work, std::size_t limit, const char* primitive) {
    if (ctx.released || queue.closed) return failure(ErrorCode::Rejected, primitive, "Queue closed");
    if (queue.pending >= limit) return failure(ErrorCode::Busy, primitive, "Queue full");
    const Ticket ticket{ctx.generation, ++ctx.sequence};
    queue.entries.emplace_back(ticket, std::move(work));
    ++queue.pending;
    return ticket;
}

template <class Work, class Notify>
Status drain(Context& ctx, Queue<Work>& queue, const char* primitive, Notify notify) {
    if (CallbackScope::contains(ctx)) return failure(ErrorCode::WrongThread, primitive, "Cannot drain in a callback");
    std::unique_lock lock(ctx.mutex);
    if (queue.draining) return failure(ErrorCode::Busy, primitive, "Drain in progress");
    if constexpr (std::is_same_v<Work, Recording>) {
        if (ctx.recording) return failure(ErrorCode::Busy, primitive, "Stop capture first");
    }
    queue.closed   = true;
    queue.draining = true;
    while (!queue.entries.empty()) {
        {
            auto entry = std::move(queue.entries.front());
            queue.entries.pop_front();
            lock.unlock();
            CallbackScope scope(ctx);
            notify(entry.first, entry.second);
        }
        lock.lock();
        --queue.pending;
    }
    queue.draining = false;
    return okStatus();
}

// No block pick can be issued until the raycast binding is available.
bool settledLocked(const Context& ctx) {
    return !ctx.inFlight && !ctx.tasks.pending && !ctx.captures.pending && !ctx.receipts.pending;
}

} // namespace

Context& activeContext() {
    static Context* const context = new Context{};
    return *context;
}

Context* createContext() {
    try {
        return new Context{};
    } catch (...) {
        return nullptr;
    }
}

void destroyContext(Context* context) { delete context; }

namespace system {

Result<StoragePaths> storagePaths(Context&) { return unavailable("storagePaths"); }

std::int64_t steadyNowNs(Context&) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::int64_t wallNowMs(Context&) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void log(Context&, LogLevel level, std::string_view message) {
#if defined(__ANDROID__)
    int priority = ANDROID_LOG_INFO;
    switch (level) {
    case LogLevel::Trace:
        priority = ANDROID_LOG_VERBOSE;
        break;
    case LogLevel::Debug:
        priority = ANDROID_LOG_DEBUG;
        break;
    case LogLevel::Info:
        break;
    case LogLevel::Warn:
        priority = ANDROID_LOG_WARN;
        break;
    case LogLevel::Error:
        priority = ANDROID_LOG_ERROR;
        break;
    }
    const auto length = std::min<std::size_t>(message.size(), std::numeric_limits<int>::max());
    __android_log_print(priority, "Playback", "%.*s", static_cast<int>(length), message.empty() ? "" : message.data());
#else
    (void)level;
    (void)message;
#endif
}

std::string  gameVersion(Context&) { return Version; }
std::int32_t protocolVersion(Context&) { return 0; }
std::string  platformName(Context&) { return "android"; }
std::string  activeLocale(Context&) { return "en_US"; }
bool         isTouchPrimary(Context&) { return true; }

Result<std::vector<ResourcePackEntry>> activeResourcePacks(Context&) { return unavailable("activeResourcePacks"); }

Result<ResourcePackMountReport> mountResourcePacks(Context&, const std::vector<ResourcePackEntry>&) {
    return unavailable("mountResourcePacks");
}

Status unmountResourcePacks(Context&) { return unavailable("unmountResourcePacks"); }

Status beginRecordingPackCapture(Context&, std::string_view) { return unavailable("beginRecordingPackCapture"); }
Status
observeRecordingPackConfigPackets(Context&, const std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>>&) {
    return unavailable("observeRecordingPackConfigPackets");
}
Status cancelRecordingPackCapture(Context&, bool) { return unavailable("cancelRecordingPackCapture"); }
Result<PackExportOutput> takeRecordingPackExport(Context&) { return unavailable("takeRecordingPackExport"); }

Result<Ticket> postToGameThread(
    Context&                         ctx,
    WorldGuard                       guard,
    std::function<void()>            task,
    std::function<void(TaskOutcome)> completion
) {
    if (!task || !completion) return failure(ErrorCode::InvalidArgument, "postToGameThread", "Missing callback");
    GameTask        work{guard, std::move(task), std::move(completion)};
    std::lock_guard lock(ctx.mutex);
    if (guard != ctx.session.guard) return failure(ErrorCode::StaleSession, "postToGameThread", "World guard expired");
    return enqueue(ctx, ctx.tasks, std::move(work), 256, "postToGameThread");
}

std::size_t pendingTaskCount(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    return ctx.tasks.pending;
}

Status drainTasks(Context& ctx) {
    // Without tick ingress shutdown is the only dispatch point. Do not advance simulation here.
    return drain(ctx, ctx.tasks, "drainTasks", [&](Ticket, GameTask& task) {
        const auto guard = client::sessionState(ctx).guard;
        task.complete(task.guard == guard ? TaskOutcome::Shutdown : TaskOutcome::Cancelled);
    });
}

bool isSettled(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    return settledLocked(ctx);
}

} // namespace system

namespace client {

Status probeStartup(Context& ctx) {
    {
        std::lock_guard lock(ctx.mutex);
        if (ctx.released) {
            if (!settledLocked(ctx)) return failure(ErrorCode::Busy, "probeStartup", "Context still in use");
            ctx.generation               = nextGeneration();
            ctx.sequence                 = 0;
            ctx.session                  = {};
            ctx.session.guard.generation = ctx.generation;
            ctx.tasks.closed             = false;
            ctx.captures.closed          = false;
            ctx.receipts.closed          = false;
            ctx.renderReleased           = false;
            ctx.released                 = false;
        }
    }
    return refreshCapabilities(ctx, RefreshReason::Startup);
}

CapabilitySnapshot capabilitySnapshot(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    return ctx.capabilities;
}

Status refreshCapabilities(Context& ctx, RefreshReason reason) {
    auto                              input = measureCapabilities(reason);
    mc::AndroidStartupProbeReport     report;
    std::string                       diagnostics;
    std::shared_ptr<IngressCallbacks> callbacks;
    {
        std::lock_guard lock(ctx.mutex);
        input.revision   = ctx.capabilities.revision + 1;
        report           = mc::evaluateAndroidCapabilities(input);
        const auto count = report.availableCount();
        if (reason == RefreshReason::Startup || count != ctx.availableCount) {
            diagnostics = mc::formatAndroidStartupReport(report);
        }
        ctx.capabilities   = report.snapshot;
        ctx.availableCount = count;
        if (ctx.ingress && ctx.ingress->onCapabilitiesChanged) {
            callbacks = ctx.ingress;
            ++ctx.inFlight;
        }
    }
    if (!diagnostics.empty()) system::log(ctx, LogLevel::Info, diagnostics);
    if (!callbacks) return okStatus();
    CallbackScope scope(ctx);
    bool          failed = false;
    try {
        callbacks->onCapabilitiesChanged(report.snapshot);
    } catch (...) {
        failed = true;
    }
    callbacks.reset();
    std::lock_guard lock(ctx.mutex);
    if (--ctx.inFlight == 0) ctx.idle.notify_all();
    if (failed) return failure(ErrorCode::Failed, "refreshCapabilities", "Capability callback threw");
    return okStatus();
}

SessionState sessionState(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    return ctx.session;
}

Status setPacketCaptureEnabled(Context&, bool) { return unavailable("setPacketCaptureEnabled"); }
Status setCapturePaused(Context&, bool) { return unavailable("setCapturePaused"); }
Status setReplayIsolation(Context&, bool) { return unavailable("setReplayIsolation"); }

Status installIngress(Context& ctx, IngressCallbacks callbacks) {
    auto            ingress = std::make_shared<IngressCallbacks>(std::move(callbacks));
    std::lock_guard lock(ctx.mutex);
    if (ctx.released) return failure(ErrorCode::Rejected, "installIngress", "Context released");
    if (ctx.ingress || ctx.inFlight) return failure(ErrorCode::Busy, "installIngress", "Ingress still active");
    ctx.ingress = std::move(ingress);
    return okStatus();
}

Status detachIngress(Context& ctx) {
    std::shared_ptr<IngressCallbacks> detached;
    std::lock_guard                   lock(ctx.mutex);
    detached.swap(ctx.ingress);
    return okStatus();
}

Status quiesceCallbacks(Context& ctx) {
    if (CallbackScope::contains(ctx)) return failure(ErrorCode::WrongThread, "quiesceCallbacks", "Cannot wait on self");
    std::unique_lock lock(ctx.mutex);
    if (ctx.ingress) return failure(ErrorCode::Busy, "quiesceCallbacks", "Detach ingress first");
    ctx.idle.wait(lock, [&] { return ctx.inFlight == 0; });
    return okStatus();
}

Status sendPacketToClient(Context&, WorldGuard, std::uint32_t, const std::uint8_t*, std::size_t) {
    return unavailable("sendPacketToClient");
}

Status releaseResources(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    if (ctx.ingress || !settledLocked(ctx) || !ctx.overlays.empty()) {
        return failure(ErrorCode::Busy, "releaseResources", "Context still in use");
    }
    ctx.released = true;
    return okStatus();
}

} // namespace client

namespace world {

Status beginRecordingSession(Context&, const RecordingSessionInfo&) { return unavailable("beginRecordingSession"); }
Status endRecordingSession(Context&, RecordingStopKind) { return unavailable("endRecordingSession"); }
Result<std::optional<SerializedPacketData>> synthesizeItemRegistryPacket(Context&, WorldGuard) {
    return unavailable("synthesizeItemRegistryPacket");
}
Result<WorldSnapshotStepResult> stepInitialWorldSnapshot(Context&, WorldGuard, const WorldSnapshotStepRequest&) {
    return unavailable("stepInitialWorldSnapshot");
}
Status beginRotationWorldSnapshot(Context&, WorldGuard, const WorldSnapshotStepRequest&) {
    return unavailable("beginRotationWorldSnapshot");
}
Result<WorldSnapshotStepResult> stepRotationWorldSnapshot(Context&, WorldGuard, const WorldSnapshotStepRequest&, bool) {
    return unavailable("stepRotationWorldSnapshot");
}
Status discardRotationWorldSnapshot(Context&) { return unavailable("discardRotationWorldSnapshot"); }
Status notifySnapshotCommitted(Context&, const WorldSnapshotStepResult&) {
    return unavailable("notifySnapshotCommitted");
}
Status releaseSnapshotWorkers(Context&) { return unavailable("releaseSnapshotWorkers"); }
Status markSnapshotColumnsDirty(Context&, std::uint16_t, std::string_view) {
    return unavailable("markSnapshotColumnsDirty");
}
Status invalidateSnapshotCache(Context&) { return unavailable("invalidateSnapshotCache"); }
Status notifyWorldSessionChanged(Context&, std::uint64_t) { return unavailable("notifyWorldSessionChanged"); }
Status notifyDimensionChanged(Context&, std::int32_t, std::int32_t) { return unavailable("notifyDimensionChanged"); }

Result<TerrainCaptureOutput>
handleTerrainCapturePacket(Context&, std::uint16_t, std::string_view, std::optional<std::int32_t>) {
    return unavailable("handleTerrainCapturePacket");
}
Result<TerrainCaptureOutput> drainReconstructedTerrain(Context&) { return unavailable("drainReconstructedTerrain"); }
Status                       stageTerrainDimensionTransition(Context&, std::int32_t) {
    return unavailable("stageTerrainDimensionTransition");
}
Status abortTerrainDimensionStaging(Context&) { return unavailable("abortTerrainDimensionStaging"); }
Status commitTerrainDimensionTransition(Context&, std::int32_t) {
    return unavailable("commitTerrainDimensionTransition");
}
Status clearTerrainCapture(Context&) { return unavailable("clearTerrainCapture"); }

Status observePacketForEntityUpdates(
    Context&,
    std::uint16_t,
    std::string_view,
    std::int32_t,
    const LocalPlayerRemapData&,
    std::optional<std::int32_t>
) {
    return unavailable("observePacketForEntityUpdates");
}
Status promoteStagedEntityUpdates(Context&, std::int32_t) { return unavailable("promoteStagedEntityUpdates"); }
Status discardStagedEntityUpdates(Context&, std::optional<std::int32_t>) {
    return unavailable("discardStagedEntityUpdates");
}
Status                         clearEntitySamplingCaches(Context&) { return unavailable("clearEntitySamplingCaches"); }
Result<RecordingTickDeltaData> drainPersistentEntityUpdates(Context&) {
    return unavailable("drainPersistentEntityUpdates");
}
Result<RecordingTickDeltaData>
collectLiveEntityDelta(Context&, WorldGuard, const ActorPoseSample*, const LocalPlayerRemapData&) {
    return unavailable("collectLiveEntityDelta");
}

Status launchReplayWorld(Context&, const LaunchWorldRequest&) { return unavailable("launchReplayWorld"); }
Status leaveReplayWorld(Context&, WorldGuard) { return unavailable("leaveReplayWorld"); }
Status changeDimension(Context&, WorldGuard, const DimensionChangeRequest&) { return unavailable("changeDimension"); }
Status injectSubChunk(Context&, WorldGuard, const SubChunkPayload&) { return unavailable("injectSubChunk"); }

Status notifySubChunkRequestManager(Context&, WorldGuard, std::int32_t, std::int32_t, std::int8_t) {
    return unavailable("notifySubChunkRequestManager");
}

Status markChunkDirty(Context&, WorldGuard, std::int32_t, std::int32_t) { return unavailable("markChunkDirty"); }
Result<LiveWorldSnapshot> captureLiveWorldSnapshot(Context&, WorldGuard) {
    return unavailable("captureLiveWorldSnapshot");
}

Result<std::vector<LiveActorSnapshot>> enumerateLiveActors(Context&, WorldGuard) {
    return unavailable("enumerateLiveActors");
}

Status resetEntityInterpolation(Context&, WorldGuard, std::uint64_t) { return unavailable("resetEntityInterpolation"); }

Result<Ticket> requestBlockPick(Context&, WorldGuard, core::model::Vec3, core::model::Vec3) {
    return unavailable("requestBlockPick");
}

Result<BlockPickResult> pollBlockPickResult(Context&, Ticket) { return unavailable("pollBlockPickResult"); }

Status writePersistentChunk(Context&, WorldGuard, const SubChunkPayload&) {
    return unavailable("writePersistentChunk");
}

Result<SubChunkPayload> readPersistentChunk(Context&, WorldGuard, std::int32_t, std::int32_t, std::int8_t) {
    return unavailable("readPersistentChunk");
}

} // namespace world

namespace view {

Status setCameraOverride(Context&, WorldGuard, const CameraPose&) { return unavailable("setCameraOverride"); }
Status clearCameraOverride(Context&, WorldGuard) { return unavailable("clearCameraOverride"); }
Result<CameraPose>   liveCameraPose(Context&, WorldGuard) { return unavailable("liveCameraPose"); }
Result<ViewRotation> readLocalViewRotation(Context&, WorldGuard) { return unavailable("readLocalViewRotation"); }
int                  localViewSampleRate(Context&) { return 0; }
Result<std::optional<RecordingCameraSample>> captureRecordingCameraSample(Context&, WorldGuard, const CameraPose*) {
    return unavailable("captureRecordingCameraSample");
}
Status resetRecordingCameraSampleCache(Context&) { return unavailable("resetRecordingCameraSampleCache"); }
Status resetMovementCorrection(Context&, WorldGuard) { return unavailable("resetMovementCorrection"); }
Status setInputAuthority(Context&, const InputAuthorityState&) { return unavailable("setInputAuthority"); }
Status releaseInputForFocusLoss(Context&) { return okStatus(); }
Status setForceHideHud(Context&, bool) { return unavailable("setForceHideHud"); }

Status setSceneVisibility(Context&, WorldGuard, const core::model::SceneVisibility&) {
    return unavailable("setSceneVisibility");
}

Status setSubjectHidden(Context&, WorldGuard, std::uint64_t, bool) { return unavailable("setSubjectHidden"); }

Status setObserverSkinAndHud(Context&, WorldGuard, const SubjectSkinHudState&) {
    return unavailable("setObserverSkinAndHud");
}

Status setFirstPersonHandsVisible(Context&, WorldGuard, bool) { return unavailable("setFirstPersonHandsVisible"); }

Status applyWorldEnvironment(Context&, WorldGuard, const WorldEnvironmentState&) {
    return unavailable("applyWorldEnvironment");
}

Status restoreWorldEnvironment(Context&, WorldGuard) { return unavailable("restoreWorldEnvironment"); }

} // namespace view

namespace render {

Result<SurfaceMetrics> surfaceMetrics(Context&) { return unavailable("surfaceMetrics"); }

Status registerOverlayRenderer(Context& ctx, IOverlayRenderer& renderer) {
    std::lock_guard lock(ctx.mutex);
    if (ctx.released || ctx.renderReleased) {
        return failure(ErrorCode::Rejected, "registerOverlayRenderer", "Render resources released");
    }
    ctx.overlays.insert(&renderer);
    return okStatus();
}

Status unregisterOverlayRenderer(Context& ctx, IOverlayRenderer& renderer) {
    std::lock_guard lock(ctx.mutex);
    ctx.overlays.erase(&renderer);
    return okStatus();
}

Result<Ticket>
requestFrameCapture(Context& ctx, FrameCaptureRequest request, std::function<void(FrameCaptureReceipt)> completion) {
    Capture         work{request, std::move(completion)};
    std::lock_guard lock(ctx.mutex);
    if (!ctx.capabilities.screenPreview.available) return unavailable("requestFrameCapture");
    if (!work.complete) return failure(ErrorCode::InvalidArgument, "requestFrameCapture", "Missing completion");
    return enqueue(ctx, ctx.captures, std::move(work), 8, "requestFrameCapture");
}

std::size_t pendingCaptureCount(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    return ctx.captures.pending;
}

Status drainCaptures(Context& ctx) {
    return drain(ctx, ctx.captures, "drainCaptures", [](Ticket ticket, Capture& capture) {
        FrameCaptureReceipt receipt;
        receipt.ticket     = ticket;
        receipt.frameIndex = capture.request.frameIndex;
        receipt.error      = failure(ErrorCode::Cancelled, "requestFrameCapture", "Render shutdown");
        capture.complete(std::move(receipt));
    });
}

Status setExportClockOverride(Context&, double) { return unavailable("setExportClockOverride"); }
Status clearExportClockOverride(Context&) { return okStatus(); }
Status setExportEcoMode(Context&, bool) { return unavailable("setExportEcoMode"); }

Status releaseRenderResources(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    if (ctx.captures.pending || !ctx.overlays.empty()) {
        return failure(ErrorCode::Busy, "releaseRenderResources", "Render resources still in use");
    }
    ctx.captures.closed = true;
    ctx.renderReleased  = true;
    return okStatus();
}

} // namespace render

namespace audio {

Result<Ticket>
startCapture(Context& ctx, std::function<void(AudioChunk)> onChunk, std::function<void(AudioReceipt)> completion) {
    Recording       work{std::move(onChunk), std::move(completion)};
    std::lock_guard lock(ctx.mutex);
    if (!ctx.capabilities.fmodCapture.available) return unavailable("startCapture");
    if (!work.chunk || !work.complete) return failure(ErrorCode::InvalidArgument, "startCapture", "Missing callback");
    if (ctx.recording) return failure(ErrorCode::Busy, "startCapture", "Already capturing");
    auto result   = enqueue(ctx, ctx.receipts, std::move(work), 8, "startCapture");
    ctx.recording = isOk(result);
    return result;
}

Status stopCapture(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    ctx.recording = false;
    return okStatus();
}

Status setMasterGain(Context&, float linearGain) {
    if (!std::isfinite(linearGain) || linearGain < 0.0f) {
        return failure(ErrorCode::InvalidArgument, "setMasterGain", "Gain must be finite and nonnegative");
    }
    return unavailable("setMasterGain");
}

Status flushGainRelease(Context&) { return okStatus(); }

std::size_t pendingReceiptCount(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    return ctx.receipts.pending;
}

Status drainReceipts(Context& ctx) {
    return drain(ctx, ctx.receipts, "drainReceipts", [](Ticket ticket, Recording& recording) {
        recording.complete(
            {ticket, TaskOutcome::Shutdown, 0, failure(ErrorCode::Cancelled, "startCapture", "Audio shutdown")}
        );
    });
}

Status releaseAudioResources(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    if (ctx.recording || ctx.receipts.pending) {
        return failure(ErrorCode::Busy, "releaseAudioResources", "Audio resources still in use");
    }
    ctx.receipts.closed = true;
    return okStatus();
}

} // namespace audio
} // namespace playback::game
