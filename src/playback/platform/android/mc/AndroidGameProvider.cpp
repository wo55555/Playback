#include "playback/game/Audio.h"
#include "playback/game/Client.h"
#include "playback/game/Render.h"
#include "playback/game/System.h"
#include "playback/game/View.h"
#include "playback/game/World.h"
#include "playback/platform/android/mc/AndroidCapabilityProbe.h"
#include "playback/platform/android/mc/AndroidProviderBindings.h"
#include "playback/ports/PlatformHost.h"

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
constexpr char Pending[] = "Android native provider binding unavailable";

Error failure(ErrorCode code, const char* primitive, const char* reason) {
    return makeError(code, Version, primitive, reason);
}

Error unavailable(const char* primitive, const char* reason = Pending) {
    return failure(ErrorCode::Unavailable, primitive, reason);
}

mc::AndroidStartupProbeInput measureCapabilities(
    RefreshReason                                                         reason,
    [[maybe_unused]] const std::shared_ptr<mc::AndroidProviderCallbacks>& bindings
) {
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
    input.clientTickBound            = true;
    input.packetCaptureBound         = true;
    if (bindings && bindings->hasPacketCodec) {
        try {
            input.packetCodecBound = bindings->hasPacketCodec();
        } catch (...) {
            input.packetCodecBound = false;
        }
    }
#else
    input.preloaderBackendAvailable = false;
#endif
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

// The winner owns the pending count until its callback returns. A late runtime
// callback sees nullptr even after context destruction or generation rollover.
using Claim = std::shared_ptr<std::atomic<Context*>>;

struct GameTask {
    Claim                            claim;
    std::weak_ptr<int>               dispatchLifetime;
    WorldGuard                       guard;
    std::function<void()>            run;
    std::function<void(TaskOutcome)> complete;
};

struct Capture {
    Claim                                    claim;
    FrameCaptureRequest                      request;
    std::function<void(FrameCaptureReceipt)> complete;
};

struct Recording {
    Claim                             claim;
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
    std::mutex                                    mutex;
    std::condition_variable                       idle;
    std::uint64_t                                 generation{nextGeneration()};
    std::uint64_t                                 sequence{0};
    CapabilitySnapshot                            capabilities{snapshot(0)};
    std::size_t                                   availableCount{0};
    SessionState                                  session{};
    std::shared_ptr<mc::AndroidProviderCallbacks> bindings;
    std::optional<RecordingSessionInfo>           recordingSession;
    WorldGuard                                    recordingWorld{};
    bool                                          packetCaptureEnabled{false};
    bool                                          capturePaused{false};
    std::shared_ptr<IngressCallbacks>             ingress;
    std::size_t                                   inFlightCallbacks{0};
    Queue<GameTask>                               tasks;
    Queue<Capture>                                captures;
    Queue<Recording>                              receipts;
    std::unordered_set<IOverlayRenderer*>         overlays;
    bool                                          recording{false};
    bool                                          renderReleased{false};
    bool                                          released{false};

    Context() { session.guard.generation = generation; }
};

namespace {

std::shared_ptr<mc::AndroidProviderCallbacks> bindingsOf(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    return ctx.bindings;
}

WorldGuard currentGuardLocked(const Context& ctx) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    const auto& rt = platform::android::AndroidGameRuntime::instance();
    return {ctx.generation, rt.worldSessionId(), rt.readLocalDimensionId()};
#else
    return ctx.session.guard;
#endif
}

template <class Callback, class Sample>
bool dispatch(Context& ctx, Callback IngressCallbacks::* member, const Sample& sample) {
    std::shared_ptr<IngressCallbacks> ingress;
    {
        std::lock_guard lock(ctx.mutex);
        if (!ctx.ingress || !(ctx.ingress.get()->*member)) return true;
        if constexpr (std::is_same_v<Sample, PacketView> || std::is_same_v<Sample, MemorySoundEvent>) {
            if (ctx.capturePaused) return true;
        }
        if constexpr (std::is_same_v<Sample, TickSample> || std::is_same_v<Sample, ClientUpdateSample>) {
            if (sample.guard != currentGuardLocked(ctx)) return true;
        }
        ingress = ctx.ingress;
        ++ctx.inFlightCallbacks;
    }
    CallbackScope scope(ctx);
    bool          success = true;
    try {
        (ingress.get()->*member)(sample);
    } catch (...) {
        success = false;
    }
    ingress.reset();
    std::lock_guard lock(ctx.mutex);
    if (--ctx.inFlightCallbacks == 0) ctx.idle.notify_all();
    return success;
}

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
bool settle(const Claim& claim, Queue<Work> Context::* member, Notify notify) {
    auto* owner = claim->exchange(nullptr);
    if (!owner) return false;
    auto&            ctx   = *owner;
    auto&            queue = ctx.*member;
    std::unique_lock lock(ctx.mutex);
    const auto       it = std::find_if(queue.entries.begin(), queue.entries.end(), [&](const auto& entry) {
        return entry.second.claim == claim;
    });
    {
        auto entry = std::move(*it);
        queue.entries.erase(it);
        lock.unlock();
        CallbackScope scope(ctx);
        try {
            notify(entry.first, entry.second);
        } catch (...) {
            // A throwing consumer must not strand the queue during shutdown.
        }
    }
    lock.lock();
    --queue.pending;
    ctx.idle.notify_all();
    return true;
}

void finishTask(Context& ctx, GameTask& task, TaskOutcome outcome) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (platform::android::AndroidGameRuntime::instance().isStopping()) outcome = TaskOutcome::Shutdown;
#endif
    {
        std::lock_guard lock(ctx.mutex);
        if (task.guard != currentGuardLocked(ctx)) outcome = TaskOutcome::Cancelled;
    }
    if (outcome == TaskOutcome::Executed) {
        try {
            task.run();
        } catch (...) {
            // Execution started; still deliver its terminal notification.
        }
    }
    task.complete(outcome);
}

// Runtime eviction can occur on a producer thread and drops the closure silently.
// Observe its lifetime on the next game-thread event, never inside its destructor.
void settleEvictions(Context& ctx) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (!platform::android::AndroidGameRuntime::instance().isOnGameThread()) return;
#endif
    for (;;) {
        Claim claim;
        {
            std::lock_guard lock(ctx.mutex);
            for (const auto& entry : ctx.tasks.entries) {
                const auto& task = entry.second;
                if (task.dispatchLifetime.expired() && task.claim->load()) {
                    claim = task.claim;
                    break;
                }
            }
        }
        if (!claim) return;
        settle(claim, &Context::tasks, [&](Ticket, GameTask& task) { finishTask(ctx, task, TaskOutcome::Evicted); });
    }
}

template <class Work, class Notify>
Status drain(Context& ctx, Queue<Work> Context::* member, const char* primitive, Notify notify) {
    auto& queue = ctx.*member;
    if (CallbackScope::contains(ctx)) return failure(ErrorCode::WrongThread, primitive, "Cannot drain in a callback");
    std::unique_lock lock(ctx.mutex);
    if (queue.draining) return failure(ErrorCode::Busy, primitive, "Drain in progress");
    if constexpr (std::is_same_v<Work, Recording>) {
        if (ctx.recording) return failure(ErrorCode::Busy, primitive, "Stop capture first");
    }
    queue.closed   = true;
    queue.draining = true;
    while (!queue.entries.empty()) {
        auto claim = queue.entries.front().second.claim;
        if (!claim->load()) {
            ctx.idle.wait(lock);
            continue;
        }
        lock.unlock();
        settle(claim, member, notify);
        lock.lock();
    }
    ctx.idle.wait(lock, [&] { return queue.pending == 0; });
    queue.draining = false;
    return okStatus();
}

// No block pick can be issued until the raycast binding is available.
bool settledLocked(const Context& ctx) {
    return !ctx.inFlightCallbacks && !ctx.tasks.pending && !ctx.captures.pending && !ctx.receipts.pending;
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

Result<StoragePaths> storagePaths(Context&) {
    auto* host = ports::tryPlatformHost();
    if (!host) return unavailable("storagePaths", "Platform host not attached");
    const auto root   = host->dataDir();
    const auto config = host->configDir();
    if (root.empty() || config.empty()) return unavailable("storagePaths", "Storage directories not initialized");
    return StoragePaths{root.string(), (root / "replays").string(), (root / "cache").string(), config.string()};
}

std::int64_t steadyNowNs(Context&) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::int64_t wallNowMs(Context&) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void log(Context&, LogLevel level, std::string_view message) {
    if (auto* host = ports::tryPlatformHost()) {
        host->log(static_cast<ports::LogLevel>(level), message);
        return;
    }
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
std::int32_t protocolVersion(Context& ctx) {
    auto bindings = bindingsOf(ctx);
    if (bindings && bindings->protocolVersion) return bindings->protocolVersion();
    auto* host = ports::tryPlatformHost();
    return host ? host->currentProtocolVersion() : 0;
}
std::string platformName(Context&) { return "android"; }
std::string activeLocale(Context&) { return "en_US"; }
bool        isTouchPrimary(Context&) { return true; }

Result<std::vector<ResourcePackEntry>> activeResourcePacks(Context&) { return unavailable("activeResourcePacks"); }

Result<ResourcePackMountReport> mountResourcePacks(Context&, const std::vector<ResourcePackEntry>&) {
    return unavailable("mountResourcePacks");
}

Status unmountResourcePacks(Context&) { return unavailable("unmountResourcePacks"); }

constexpr char NoPackCapture[] = "Recording pack embedding is not bound on Android";
Status         beginRecordingPackCapture(Context&, std::string_view) {
    return unavailable("beginRecordingPackCapture", NoPackCapture);
}
Status
observeRecordingPackConfigPackets(Context&, const std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>>&) {
    return unavailable("observeRecordingPackConfigPackets", NoPackCapture);
}
Status cancelRecordingPackCapture(Context&, bool) { return unavailable("cancelRecordingPackCapture", NoPackCapture); }
Result<PackExportOutput> takeRecordingPackExport(Context&) {
    return unavailable("takeRecordingPackExport", NoPackCapture);
}

Result<Ticket> postToGameThread(
    Context&                         ctx,
    WorldGuard                       guard,
    std::function<void()>            task,
    std::function<void(TaskOutcome)> completion
) {
    if (!task || !completion) return failure(ErrorCode::InvalidArgument, "postToGameThread", "Missing callback");
    auto             claim    = std::make_shared<std::atomic<Context*>>(&ctx);
    auto             lifetime = std::make_shared<int>(0);
    GameTask         work{claim, lifetime, guard, std::move(task), std::move(completion)};
    std::unique_lock lock(ctx.mutex);
    if (guard != currentGuardLocked(ctx))
        return failure(ErrorCode::StaleSession, "postToGameThread", "World guard expired");
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto& rt = platform::android::AndroidGameRuntime::instance();
    if (!rt.isClientTickReady()) return unavailable("postToGameThread", "Game thread dispatch not ready");
    auto result = enqueue(ctx, ctx.tasks, std::move(work), 256, "postToGameThread");
    lock.unlock();
    if (!isOk(result)) return result;
    try {
        rt.enqueueGameThreadCallback([claim, lifetime, owner = &ctx] {
            (void)lifetime;
            settle(claim, &Context::tasks, [owner](Ticket, GameTask& queued) {
                finishTask(*owner, queued, TaskOutcome::Executed);
            });
        });
    } catch (...) {
        if (settle(claim, &Context::tasks, [](Ticket, GameTask&) {})) {
            return failure(ErrorCode::Failed, "postToGameThread", "Runtime submission failed");
        }
    }
    return result;
#else
    return unavailable("postToGameThread", "Game thread runtime unavailable");
#endif
}

std::size_t pendingTaskCount(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    return ctx.tasks.pending;
}

Status drainTasks(Context& ctx) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (pendingTaskCount(ctx) && !platform::android::AndroidGameRuntime::instance().isOnGameThread()) {
        return failure(ErrorCode::WrongThread, "drainTasks", "Pending tasks require the game thread");
    }
#endif
    return drain(ctx, &Context::tasks, "drainTasks", [&](Ticket, GameTask& task) {
        finishTask(ctx, task, task.dispatchLifetime.expired() ? TaskOutcome::Evicted : TaskOutcome::Shutdown);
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
    auto                          input = measureCapabilities(reason, bindingsOf(ctx));
    mc::AndroidStartupProbeReport report;
    std::string                   diagnostics;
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
    }
    if (!diagnostics.empty()) system::log(ctx, LogLevel::Info, diagnostics);
    if (!dispatch(ctx, &IngressCallbacks::onCapabilitiesChanged, report.snapshot)) {
        return failure(ErrorCode::Failed, "refreshCapabilities", "Capability callback threw");
    }
    return okStatus();
}

SessionState sessionState(Context& ctx) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    const auto&  rt        = platform::android::AndroidGameRuntime::instance();
    const auto   world     = rt.activeWorldIdentity();
    const auto   identity  = rt.readLocalIdentity();
    const auto   dimension = rt.readDimensionTransitionSnapshot();
    SessionState state;
    state.inWorld      = rt.isInWorld();
    state.inServer     = rt.isInServer();
    state.networkReady = rt.isPacketReplayReady() && !rt.isStopping();
    {
        std::lock_guard lock(ctx.mutex);
        state.guard = {ctx.generation, rt.worldSessionId(), dimension.localDimensionId};
    }
    state.dimensionId             = dimension.localDimensionId;
    state.loadingScreenVisible    = dimension.loadingScreenVisible;
    state.waitingForDimensionAck  = dimension.waitingForAck;
    state.playerAvailable         = dimension.playerAvailable;
    state.clientAvailable         = dimension.clientAvailable;
    state.readyToRender           = dimension.readyToRender;
    state.hasDimensionHeightRange = dimension.dimensionMinHeight && dimension.dimensionMaxHeight
                                 && *dimension.dimensionMinHeight < *dimension.dimensionMaxHeight;
    state.dimensionMinHeight     = dimension.dimensionMinHeight.value_or(state.dimensionMinHeight);
    state.dimensionMaxHeight     = dimension.dimensionMaxHeight.value_or(state.dimensionMaxHeight);
    state.dimensionName          = dimension.dimensionName;
    state.degradedDimensionRange = !state.hasDimensionHeightRange;
    if (!state.guard.sessionId || world.worldSessionId != state.guard.sessionId) return state;
    state.worldName  = world.worldName;
    state.worldReady = state.inWorld && rt.isClientTickReady() && state.readyToRender && state.playerAvailable
                    && state.clientAvailable && !state.loadingScreenVisible && !state.waitingForDimensionAck
                    && state.dimensionId >= 0;
    if (identity.worldSessionId == state.guard.sessionId) {
        state.localActorId   = identity.uniqueId.value_or(0);
        state.localRuntimeId = identity.runtimeId.value_or(0);
        if (identity.uuid)
            std::copy(identity.uuid->begin(), identity.uuid->end(), state.localPlayerUuid.emplace().bytes);
        state.localIdentityTrusted = identity.isValid();
    }
    return state;
#else
    std::lock_guard lock(ctx.mutex);
    return ctx.session;
#endif
}

Status setPacketCaptureEnabled(Context& ctx, bool enabled) {
    std::lock_guard lock(ctx.mutex);
    if (ctx.released) return failure(ErrorCode::Rejected, "setPacketCaptureEnabled", "Context released");
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto&      rt            = platform::android::AndroidGameRuntime::instance();
    const bool ready         = rt.isPacketCaptureReady() && !rt.isStopping();
    ctx.packetCaptureEnabled = enabled && ready;
    rt.setRecordingPacketsActive(ctx.packetCaptureEnabled && !ctx.capturePaused);
    if (ready) return okStatus();
#else
    (void)enabled;
#endif
    return unavailable("setPacketCaptureEnabled", "Packet capture hooks not ready");
}

Status setCapturePaused(Context& ctx, bool paused) {
    std::lock_guard lock(ctx.mutex);
    if (ctx.released) return failure(ErrorCode::Rejected, "setCapturePaused", "Context released");
    ctx.capturePaused = paused;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto& rt = platform::android::AndroidGameRuntime::instance();
    rt.setRecordingPacketsActive(ctx.packetCaptureEnabled && !paused && rt.isPacketCaptureReady() && !rt.isStopping());
#endif
    return okStatus();
}

Status setReplayIsolation(Context& ctx, bool active) {
    {
        std::lock_guard lock(ctx.mutex);
        if (ctx.released) return failure(ErrorCode::Rejected, "setReplayIsolation", "Context released");
    }
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto&      rt         = platform::android::AndroidGameRuntime::instance();
    const bool joined     = active && rt.isInWorld();
    const auto transition = rt.readDimensionTransitionSnapshot();
    rt.setReplayIsolation(active, joined, joined && transition.readyToRender && !transition.waitingForAck);
    return okStatus();
#else
    (void)active;
    return unavailable("setReplayIsolation", "Replay runtime unavailable");
#endif
}

Status installIngress(Context& ctx, IngressCallbacks callbacks) {
    auto            ingress = std::make_shared<IngressCallbacks>(std::move(callbacks));
    std::lock_guard lock(ctx.mutex);
    if (ctx.released) return failure(ErrorCode::Rejected, "installIngress", "Context released");
    if (ctx.ingress || ctx.inFlightCallbacks) return failure(ErrorCode::Busy, "installIngress", "Ingress still active");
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
    ctx.idle.wait(lock, [&] { return ctx.inFlightCallbacks == 0; });
    return okStatus();
}

Status sendPacketToClient(Context&, WorldGuard, std::uint32_t, const std::uint8_t*, std::size_t) {
    return unavailable("sendPacketToClient");
}

Status releaseResources(Context& ctx) {
    std::shared_ptr<mc::AndroidProviderCallbacks> detached;
    std::lock_guard                               lock(ctx.mutex);
    if (ctx.ingress || !settledLocked(ctx) || !ctx.overlays.empty()) {
        return failure(ErrorCode::Busy, "releaseResources", "Context still in use");
    }
    detached.swap(ctx.bindings);
    ctx.recordingSession.reset();
    ctx.recordingWorld = {};
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (ctx.packetCaptureEnabled) platform::android::AndroidGameRuntime::instance().setRecordingPacketsActive(false);
#endif
    ctx.packetCaptureEnabled = false;
    ctx.capturePaused        = false;
    ctx.released             = true;
    return okStatus();
}

} // namespace client

namespace world {

constexpr char NoSnapshot[] = "Native world snapshot capture is not bound on Android";
constexpr char NoTerrain[]  = "Terrain reconstruction is not bound on Android";
constexpr char NoEntities[] = "Native entity sampling is not bound on Android";

Status beginRecordingSession(Context& ctx, const RecordingSessionInfo& session) {
    std::lock_guard lock(ctx.mutex);
    if (ctx.released) return failure(ErrorCode::Rejected, "beginRecordingSession", "Context released");
    if (ctx.recordingSession && *ctx.recordingSession != session) {
        return failure(ErrorCode::Busy, "beginRecordingSession", "Another recording is active");
    }
    ctx.recordingSession = session;
    ctx.recordingWorld   = currentGuardLocked(ctx);
    return okStatus();
}

Status endRecordingSession(Context& ctx, RecordingStopKind) {
    std::lock_guard lock(ctx.mutex);
    ctx.recordingSession.reset();
    ctx.recordingWorld = {};
    return okStatus();
}
Result<std::optional<SerializedPacketData>> synthesizeItemRegistryPacket(Context&, WorldGuard) {
    return unavailable("synthesizeItemRegistryPacket", "Item registry serialization is not bound on Android");
}
Result<WorldSnapshotStepResult> stepInitialWorldSnapshot(Context&, WorldGuard, const WorldSnapshotStepRequest&) {
    return unavailable("stepInitialWorldSnapshot", NoSnapshot);
}
Status beginRotationWorldSnapshot(Context&, WorldGuard, const WorldSnapshotStepRequest&) {
    return unavailable("beginRotationWorldSnapshot", NoSnapshot);
}
Result<WorldSnapshotStepResult> stepRotationWorldSnapshot(Context&, WorldGuard, const WorldSnapshotStepRequest&, bool) {
    return unavailable("stepRotationWorldSnapshot", NoSnapshot);
}
Status discardRotationWorldSnapshot(Context&) { return unavailable("discardRotationWorldSnapshot", NoSnapshot); }
Status notifySnapshotCommitted(Context&, const WorldSnapshotStepResult&) {
    return unavailable("notifySnapshotCommitted", NoSnapshot);
}
Status releaseSnapshotWorkers(Context&) { return unavailable("releaseSnapshotWorkers", NoSnapshot); }
Status markSnapshotColumnsDirty(Context&, std::uint16_t, std::string_view) {
    return unavailable("markSnapshotColumnsDirty", NoSnapshot);
}
Status invalidateSnapshotCache(Context&) { return unavailable("invalidateSnapshotCache", NoSnapshot); }
Status notifyWorldSessionChanged(Context& ctx, std::uint64_t sessionId) {
    std::lock_guard lock(ctx.mutex);
    if (ctx.recordingSession && ctx.recordingWorld.sessionId != sessionId) {
        ctx.recordingWorld = {ctx.generation, sessionId, currentGuardLocked(ctx).dimensionId};
    }
    return okStatus();
}
Status notifyDimensionChanged(Context& ctx, std::int32_t, std::int32_t dimensionId) {
    std::lock_guard lock(ctx.mutex);
    if (ctx.recordingSession) ctx.recordingWorld.dimensionId = dimensionId;
    return okStatus();
}

Result<TerrainCaptureOutput>
handleTerrainCapturePacket(Context&, std::uint16_t, std::string_view, std::optional<std::int32_t>) {
    return unavailable("handleTerrainCapturePacket", NoTerrain);
}
Result<TerrainCaptureOutput> drainReconstructedTerrain(Context&) {
    return unavailable("drainReconstructedTerrain", NoTerrain);
}
Status stageTerrainDimensionTransition(Context&, std::int32_t) {
    return unavailable("stageTerrainDimensionTransition", NoTerrain);
}
Status abortTerrainDimensionStaging(Context&) { return unavailable("abortTerrainDimensionStaging", NoTerrain); }
Status commitTerrainDimensionTransition(Context&, std::int32_t) {
    return unavailable("commitTerrainDimensionTransition", NoTerrain);
}
Status clearTerrainCapture(Context&) { return unavailable("clearTerrainCapture", NoTerrain); }

Status observePacketForEntityUpdates(
    Context&,
    std::uint16_t,
    std::string_view,
    std::int32_t,
    const LocalPlayerRemapData&,
    std::optional<std::int32_t>
) {
    return unavailable("observePacketForEntityUpdates", NoEntities);
}
Status promoteStagedEntityUpdates(Context&, std::int32_t) {
    return unavailable("promoteStagedEntityUpdates", NoEntities);
}
Status discardStagedEntityUpdates(Context&, std::optional<std::int32_t>) {
    return unavailable("discardStagedEntityUpdates", NoEntities);
}
Status clearEntitySamplingCaches(Context&) { return unavailable("clearEntitySamplingCaches", NoEntities); }
Result<RecordingTickDeltaData> drainPersistentEntityUpdates(Context&) {
    return unavailable("drainPersistentEntityUpdates", NoEntities);
}
Result<RecordingTickDeltaData>
collectLiveEntityDelta(Context&, WorldGuard, const ActorPoseSample*, const LocalPlayerRemapData&) {
    return unavailable("collectLiveEntityDelta", NoEntities);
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
    return unavailable("captureLiveWorldSnapshot", NoSnapshot);
}

Result<std::vector<LiveActorSnapshot>> enumerateLiveActors(Context&, WorldGuard) {
    return unavailable("enumerateLiveActors", NoEntities);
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
namespace {
Result<CameraPose> readPose(Context& ctx, WorldGuard guard, const char* primitive) {
    std::lock_guard lock(ctx.mutex);
    if (ctx.released || guard != currentGuardLocked(ctx)) {
        return failure(ErrorCode::StaleSession, primitive, "World guard expired");
    }
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    const auto& rt = platform::android::AndroidGameRuntime::instance();
    if (!rt.anchors().hasCoreCameraHooks()) return unavailable(primitive, "Core camera anchors missing");
    const auto pose = rt.readLivePose();
    if (guard != currentGuardLocked(ctx)) return failure(ErrorCode::StaleSession, primitive, "World guard expired");
    if (!rt.isInWorld() || rt.isStopping() || !pose.valid || !pose.hasPosition || !pose.hasRotation) {
        return unavailable(primitive, "Live player pose unreadable");
    }
    return CameraPose{
        {pose.x, pose.y, pose.z},
        pose.yaw,
        pose.pitch,
        0.0f,
        pose.fov,
        true
    };
#else
    return unavailable(primitive, "Live camera runtime unavailable");
#endif
}
} // namespace

Result<CameraPose>   liveCameraPose(Context& ctx, WorldGuard guard) { return readPose(ctx, guard, "liveCameraPose"); }
Result<ViewRotation> readLocalViewRotation(Context& ctx, WorldGuard guard) {
    const auto result = readPose(ctx, guard, "readLocalViewRotation");
    if (const auto* error = errorOf(result)) return *error;
    const auto& pose = std::get<CameraPose>(result);
    return ViewRotation{pose.pitch, pose.yaw, true};
}
int                                          localViewSampleRate(Context&) { return 0; }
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

bool canCaptureFrame(Context& ctx, bool forExport) {
    std::lock_guard lock(ctx.mutex);
    const auto&     bindings = ctx.bindings;
    return !ctx.released && !forExport && bindings && bindings->requestThumbnailCapture;
}

Result<Ticket>
requestFrameCapture(Context& ctx, FrameCaptureRequest request, std::function<void(FrameCaptureReceipt)> completion) {
    if (!completion) return failure(ErrorCode::InvalidArgument, "requestFrameCapture", "Missing completion");
    if (request.forExport) return unavailable("requestFrameCapture", "Export capture is not bound on Android");
    auto             claim = std::make_shared<std::atomic<Context*>>(&ctx);
    Capture          work{claim, request, std::move(completion)};
    std::unique_lock lock(ctx.mutex);
    auto             bindings = ctx.bindings;
    if (!bindings || !bindings->requestThumbnailCapture)
        return unavailable("requestFrameCapture", "Thumbnail capture not attached");
    auto result = enqueue(ctx, ctx.captures, std::move(work), 8, "requestFrameCapture");
    lock.unlock();
    if (!isOk(result)) return result;
    bool accepted = false;
    try {
        accepted = bindings->requestThumbnailCapture(request.frameIndex, [claim](FrameCaptureReceipt receipt) {
            settle(claim, &Context::captures, [&](Ticket ticket, Capture& capture) {
                receipt.ticket     = ticket;
                receipt.frameIndex = capture.request.frameIndex;
                if (receipt.error.code != ErrorCode::None) {
                    receipt.rgbaBytes.clear();
                    if (receipt.error.version.empty()) receipt.error.version = Version;
                    if (receipt.error.primitive.empty()) receipt.error.primitive = "requestFrameCapture";
                    if (receipt.error.reason.empty()) receipt.error.reason = "Thumbnail capture failed";
                }
                capture.complete(std::move(receipt));
            });
        });
    } catch (...) {
        accepted = false;
    }
    // A synchronous receipt or concurrent drain may already own this ticket.
    if (!accepted && settle(claim, &Context::captures, [](Ticket, Capture&) {})) {
        return failure(ErrorCode::Rejected, "requestFrameCapture", "Thumbnail submission rejected");
    }
    return result;
}

std::size_t pendingCaptureCount(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    return ctx.captures.pending;
}

Status drainCaptures(Context& ctx) {
    return drain(ctx, &Context::captures, "drainCaptures", [](Ticket ticket, Capture& capture) {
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
    Recording       work{std::make_shared<std::atomic<Context*>>(&ctx), std::move(onChunk), std::move(completion)};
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
    return drain(ctx, &Context::receipts, "drainReceipts", [](Ticket ticket, Recording& recording) {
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

namespace playback::platform::android::mc {

void attachAndroidBindings(game::Context& ctx, AndroidProviderCallbacks callbacks) {
    auto            bindings = std::make_shared<AndroidProviderCallbacks>(std::move(callbacks));
    std::lock_guard lock(ctx.mutex);
    bindings.swap(ctx.bindings);
}

void detachAndroidBindings(game::Context& ctx) {
    std::shared_ptr<AndroidProviderCallbacks> detached;
    std::lock_guard                           lock(ctx.mutex);
    detached.swap(ctx.bindings);
}

void dispatchClientTick(game::Context& ctx, const game::TickSample& sample) {
    game::settleEvictions(ctx);
    game::dispatch(ctx, &game::IngressCallbacks::onClientTick, sample);
}

void dispatchClientUpdate(game::Context& ctx, const game::ClientUpdateSample& sample) {
    game::settleEvictions(ctx);
    game::dispatch(ctx, &game::IngressCallbacks::onClientUpdate, sample);
}

void dispatchPacket(game::Context& ctx, const game::PacketView& packet) {
    game::dispatch(ctx, &game::IngressCallbacks::onPacket, packet);
}

void dispatchSessionChanged(game::Context& ctx, const game::SessionState& session) {
    auto reason = game::RefreshReason::Manual;
    {
        std::lock_guard lock(ctx.mutex);
        if (ctx.released || session.guard.generation != ctx.generation) return;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (session.guard != game::currentGuardLocked(ctx)) return;
#endif
        if (!session.inWorld) reason = game::RefreshReason::WorldLeave;
        else if (!ctx.session.inWorld || ctx.session.guard.sessionId != session.guard.sessionId)
            reason = game::RefreshReason::WorldEnter;
        else if (ctx.session.dimensionId != session.dimensionId) reason = game::RefreshReason::DimensionChange;
        ctx.session = session;
    }
    (void)game::client::refreshCapabilities(ctx, reason);
    game::dispatch(ctx, &game::IngressCallbacks::onSessionChanged, session);
}

void dispatchMemorySound(game::Context& ctx, const game::MemorySoundEvent& event) {
    game::dispatch(ctx, &game::IngressCallbacks::onMemorySound, event);
}

void dispatchDimensionTransitionPending(game::Context& ctx, std::int32_t dimensionId) {
    game::dispatch(ctx, &game::IngressCallbacks::onDimensionTransitionPending, dimensionId);
}

void dispatchLocalViewFrame(game::Context& ctx, float deltaSeconds) {
    game::dispatch(ctx, &game::IngressCallbacks::onLocalViewFrame, deltaSeconds);
}

} // namespace playback::platform::android::mc
