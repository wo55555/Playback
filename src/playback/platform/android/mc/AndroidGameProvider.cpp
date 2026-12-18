#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/game/Audio.h"
#include "playback/game/Client.h"
#include "playback/game/Render.h"
#include "playback/game/System.h"
#include "playback/game/View.h"
#include "playback/game/World.h"
#include "playback/platform/android/mc/AndroidCapabilityProbe.h"
#include "playback/platform/android/mc/AndroidProviderBindings.h"
#include "playback/platform/android/mc/ChunkInjectionQueue.h"
#include "playback/platform/android/mc/EntityDeltaState.h"
#include "playback/platform/android/mc/ObserverSyncState.h"
#include "playback/platform/android/mc/SnapshotStepper.h"
#include "playback/platform/android/mc/TerrainReconstruction.h"
#include "playback/platform/android/mc/WorldConfiguration.h"
#include "playback/platform/android/runtime/AndroidNativePacketCodec.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/PlatformHost.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include "playback/audio/ExportAudioCapture.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/platform/android/runtime/AndroidGameRuntimePort.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#endif

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <type_traits>
#include <unordered_set>
#include <utility>

#if defined(__ANDROID__)
#include <android/log.h>
#endif

namespace playback::game {
namespace {

namespace mc  = playback::platform::android::mc;
namespace ids = core::protocol::PacketIds;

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

const char* chunkPrerequisite(auto& rt) {
    if (!rt.hasChunkSourceBinding()) return "Chunk source unavailable";
    if (!rt.hasChunkDirtyBinding()) return "Chunk dirty notification unavailable";
    if (!rt.hasSubChunkRequestBinding()) return "Subchunk request manager unavailable";
    if (!rt.isPacketReplayReady()) return "Packet replay not ready";
    return nullptr;
}

const char* snapshotPrerequisite(auto& rt) {
    if (auto error = rt.anchors().worldSnapshotAnchorError()) return error;
    if (!rt.mcDeleteFn()) return "mcDeleteFn unavailable";
    if (!rt.mcNewFn()) return "mcNewFn unavailable";
    if (!rt.isPacketCodecReady()) return "packetCodec unavailable";
    if (!rt.hasChunkSourceBinding()) return "Chunk source unavailable";
    if (!rt.hasRegistryBinding()) return "Registry capture unavailable";
    if (!rt.hasDimensionProfileBinding()) return "Dimension profiles unavailable";
    if (!rt.hasActorEnumerationBinding()) return "Actor enumeration unavailable";
    if (!rt.hasWorldSnapshotBinding()) return "World snapshot serialization unavailable";
    return nullptr;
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

    input.initialized               = rt.isInitialized();
    input.stopping                  = rt.isStopping();
    input.anchorsResolved           = st.anchorsResolved;
    input.hasClientInstance         = st.hasClient;
    input.hasScreenModel            = st.hasScreenModel;
    input.eglReady                  = platform::android::AndroidEglOverlay::instance().isEglReady();
    input.resourcePackRepoReady     = st.resourcePackRepoReady;
    input.fmodMixerAvailable        = playback::audio::exportcap::isAvailable();
    input.packetCaptureReady        = rt.isPacketCaptureReady();
    input.packetCodecReady          = rt.isPacketCodecReady();
    input.packEmbeddingReady        = rt.isPackEmbeddingReady();
    input.asyncExportReady          = false; // No detached export pipeline yet.
    input.packetReplayReady         = rt.isPacketReplayReady();
    input.persistentBlocksReady     = rt.hasPersistentBlockHooks();
    input.persistentItemsReady      = rt.hasPersistentItemHooks();
    input.hasPacketReplayAnchors    = anchors.hasPacketReplayHooks();
    input.hasPersistentBlockAnchors = anchors.hasPersistentBlockHooks();
    input.hasPersistentItemAnchors  = anchors.hasPersistentItemHooks();
    input.hasParticleAgingAnchors   = anchors.particleEngineTickVa != 0;
    input.createPacketHooked        = st.createPacketHooked;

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
    input.worldLaunchHooksInstalled =
        st.updateHooked && input.hasWorldLaunchAnchors && (!st.hasClient || !st.hasScreenModel || st.worldLaunchReady);
    input.cameraPosHooked            = rt.isCameraRenderInstalled();
    input.fovHooked                  = input.cameraPosHooked;
    input.solidSkyHooked             = rt.isSolidSkyHooked() && rt.isWorldEnvHooked();
    input.seekFreezeHooked           = rt.isSeekFreezeHooked();
    input.entityRenderHooksInstalled = rt.isEntityRenderHooksInstalled();
    input.containerKeepOpenAvailable = rt.isContainerKeepOpenAvailable();
    input.fmodHooksInstalled         = st.fmodNrtHooked;
    input.exportClockHooksInstalled  = rt.isExportClockHooksInstalled();
    input.mcUpdateGraphicsHooked     = rt.isMcUpdateGraphicsHooked();
    input.clientTickBound            = true;
    input.packetCaptureBound         = true;
    input.packetReplayBound          = true;
    input.worldLaunchBound           = true;
    input.dimensionChangeBound       = true;
    if (auto error = chunkPrerequisite(rt)) input.chunkInjectionPrereqError = error;
    else if (!rt.hasSubChunkDirectHooks()) input.chunkInjectionPrereqError = "Direct subchunk hooks unavailable";
    input.chunkInjectionBound     = input.chunkInjectionPrereqError.empty();
    input.hasWorldSnapshotAnchors = !anchors.worldSnapshotAnchorError();
    if (auto error = snapshotPrerequisite(rt)) input.worldSnapshotPrereqError = error;
    input.worldSnapshotBound            = input.hasWorldSnapshotAnchors && input.worldSnapshotPrereqError.empty();
    const bool actorTransform           = anchors.actorStateVectorOff >= 0 && anchors.actorRotationOff >= 0;
    input.hasEntityInterpolationAnchors = anchors.hasActorEnumerationAnchors() && anchors.levelFetchEntityVa
                                       && anchors.levelGetRuntimeEntityVa && actorTransform;
    if (!input.hasEntityInterpolationAnchors) input.entityInterpolationPrereqError = "Actor lookup anchors missing";
    else if (!rt.hasActorEnumerationBinding()) input.entityInterpolationPrereqError = "Actor enumeration unavailable";
    input.entityInterpolationBound = input.entityInterpolationPrereqError.empty();
    input.seekFreezeBound          = input.seekFreezeHooked;
    if (!input.hasCoreCameraAnchors) input.observerPosePrereqError = "Core camera anchors missing";
    else if (!actorTransform || !anchors.ciGetLocalPlayerVa)
        input.observerPosePrereqError = "Observer transform unavailable";
    else if (!input.cameraPosHooked) input.observerPosePrereqError = "Camera render hooks unavailable";
    input.observerPoseBound     = input.observerPosePrereqError.empty();
    input.persistentBlocksBound = true;
    input.persistentItemsBound  = true;
    input.solidSkyBound         = true;
    input.resourcePacksBound    = true;
    input.subjectHiddenBound    = bindings && bindings->resolveActorUniqueId && rt.isSubjectHidingInstalled();
    input.memoryAudioBound      = bindings && bindings->playMemorySound && bindings->clearMemorySoundCache;
    if (bindings && bindings->hasMemoryAudio) {
        try {
            input.memoryAudioReady = bindings->hasMemoryAudio();
        } catch (...) {
            input.memoryAudioReady = false;
        }
    }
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
        .resourcePacks       = pending("mountReplayArchivePacks"),
        .fmodCapture         = pending("startCapture"),
        .exportClock         = pending("setExportClockOverride"),
        .screenPreview       = pending("requestFrameCapture"),
        .blockRaycast        = pending("requestBlockPick"),
        .packetCapture       = pending("packetCapture"),
        .packetCodec         = pending("packetCodec"),
        .packEmbedding       = pending("packEmbedding"),
        .asyncExport         = pending("asyncExport"),
        .packetReplay        = pending("sendPacketToClient"),
        .persistentBlocks    = pending("applyPersistentBlockUpdates"),
        .persistentItems     = pending("applyPersistentItemUpdate"),
        .memoryAudio         = pending("playMemorySound"),
        .nativeSpatialAudio  = pending("setListener"),
        .particleAging       = pending("setParticleAgingPaused"),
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

struct ReplayLaunch {
    std::mutex               mutex;
    world::LaunchWorldStatus status;
};

struct ReplayTransition {
    std::uint64_t                      generation{};
    std::uint64_t                      sessionId{};
    std::int32_t                       target{};
    std::shared_ptr<std::atomic<bool>> cancelled{std::make_shared<std::atomic<bool>>(false)};
    std::atomic<bool>                  dispatched{false};
    std::atomic<bool>                  failed{false};
};

struct Context {
    mc::ObserverSyncTracker     observerSync;
    std::uint64_t               observerGeneration{};
    mc::RecordingCameraSampler  cameraSampler;
    mc::WorldConfigurationStore worldConfig;
    mc::EntityDeltaTracker      entityDelta;
    // Native packet dispatch can synchronously cancel or replace the queue.
    std::recursive_mutex                          chunkMutex;
    mc::ChunkInjectionQueue                       chunkQueue;
    WorldGuard                                    chunkGuard{};
    std::mutex                                    captureMutex;
    mc::SnapshotStepper                           snapshotStepper;
    mc::TerrainReconstruction                     terrainCapture;
    std::mutex                                    mutex;
    std::condition_variable                       idle;
    std::uint64_t                                 generation{nextGeneration()};
    std::uint64_t                                 sequence{0};
    CapabilitySnapshot                            capabilities{snapshot(0)};
    std::size_t                                   availableCount{0};
    SessionState                                  session{};
    std::shared_ptr<ReplayLaunch>                 launch;
    std::shared_ptr<ReplayTransition>             transition;
    ReplayResourcePackStatusData                  packs;
    core::replay::EntityVisibilityState           visibility;
    WorldGuard                                    visibilityGuard{};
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

WorldGuard currentGuard(Context& ctx) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    const auto&     rt        = platform::android::AndroidGameRuntime::instance();
    const auto      session   = rt.worldSessionId();
    const auto      dimension = rt.readLocalDimensionId();
    std::lock_guard lock(ctx.mutex);
    return {ctx.generation, session, dimension};
#else
    std::lock_guard lock(ctx.mutex);
    return ctx.session.guard;
#endif
}

// Never hold the context lock across a call into the runtime: delivery can re-enter ingress.
template <class T = std::monostate, class Fn>
Result<T> onGameThread(Context& ctx, const char* primitive, std::optional<WorldGuard> guard, [[maybe_unused]] Fn&& fn) {
    {
        std::lock_guard lock(ctx.mutex);
        if (ctx.released) return failure(ErrorCode::Rejected, primitive, "Context released");
    }
    if (guard && *guard != currentGuard(ctx)) return failure(ErrorCode::StaleSession, primitive, "World guard expired");
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto& rt = platform::android::AndroidGameRuntime::instance();
    if (rt.isStopping() || !rt.isInitialized()) return unavailable(primitive, "Runtime not active");
    if (!rt.isOnGameThread()) return failure(ErrorCode::WrongThread, primitive, "Game thread required");
    if (guard && (!guard->sessionId || !rt.isInWorld())) return unavailable(primitive, "No active world");
    return fn(rt);
#else
    return unavailable(primitive);
#endif
}

template <class Callback, class Sample>
bool dispatch(Context& ctx, Callback IngressCallbacks::* member, const Sample& sample) {
    if constexpr (std::is_same_v<Sample, TickSample> || std::is_same_v<Sample, ClientUpdateSample>) {
        if (sample.guard != currentGuard(ctx)) return !std::is_same_v<Sample, TickSample>;
    }
    std::shared_ptr<IngressCallbacks> ingress;
    {
        std::lock_guard lock(ctx.mutex);
        constexpr bool  skipped = !std::is_same_v<Sample, TickSample>;
        if (!ctx.ingress || !(ctx.ingress.get()->*member)) return skipped;
        if constexpr (std::is_same_v<Sample, PacketView> || std::is_same_v<Sample, MemorySoundEvent>) {
            if (ctx.capturePaused) return true;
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
    if (task.guard != currentGuard(ctx)) outcome = TaskOutcome::Cancelled;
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
    StoragePaths paths{root.string(), (root / "replays").string(), (root / "cache").string(), config.string()};
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    paths.worldsRoot = platform::android::AndroidGameRuntime::instance().worldsRootPath().string();
#endif
    return paths;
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

Status mountReplayArchivePacks(Context& ctx, std::string_view path) {
    return onGameThread(ctx, "mountReplayArchivePacks", {}, [&](auto& rt) -> Status {
        if (path.empty()) return failure(ErrorCode::InvalidArgument, "mountReplayArchivePacks", "Missing archive path");
        if (!rt.areResourcePacksReady()) return unavailable("mountReplayArchivePacks");
        const bool mounted = rt.mountReplayResourcePacks(std::filesystem::path(path));
        {
            std::lock_guard lock(ctx.mutex);
            ctx.packs                = {};
            ctx.packs.hasServerPacks = mounted;
            ctx.packs.loaded         = mounted;
            if (!mounted) ctx.packs.error = "Archive mount failed";
        }
        (void)client::refreshCapabilities(ctx, RefreshReason::ResourcePackMount);
        if (!mounted) return failure(ErrorCode::Failed, "mountReplayArchivePacks", "Archive mount failed");
        return okStatus();
    });
}

ReplayResourcePackStatusData replayResourcePackStatus(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    return ctx.packs;
}

Status unmountResourcePacks(Context& ctx) {
    return onGameThread(ctx, "unmountResourcePacks", {}, [&](auto& rt) -> Status {
        const auto packs = replayResourcePackStatus(ctx);
        if (!packs.loaded && packs.error.empty()) return okStatus();
        const bool removed = rt.unmountReplayResourcePacks();
        {
            std::lock_guard lock(ctx.mutex);
            if (removed) ctx.packs = {};
            else ctx.packs.error = "Archive unmount failed";
        }
        (void)client::refreshCapabilities(ctx, RefreshReason::ResourcePackMount);
        if (!removed) return failure(ErrorCode::Failed, "unmountResourcePacks", "Archive unmount failed");
        return okStatus();
    });
}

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
    auto     claim    = std::make_shared<std::atomic<Context*>>(&ctx);
    auto     lifetime = std::make_shared<int>(0);
    GameTask work{claim, lifetime, guard, std::move(task), std::move(completion)};
    if (guard != currentGuard(ctx)) return failure(ErrorCode::StaleSession, "postToGameThread", "World guard expired");
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto& rt = platform::android::AndroidGameRuntime::instance();
    if (!rt.isClientTickReady()) return unavailable("postToGameThread", "Game thread dispatch not ready");
    std::unique_lock lock(ctx.mutex);
    if (guard.generation != ctx.generation)
        return failure(ErrorCode::StaleSession, "postToGameThread", "Context expired");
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
        input.revision                   = ctx.capabilities.revision + 1;
        input.lastResourcePackMountError = ctx.packs.error;
        report                           = mc::evaluateAndroidCapabilities(input);
        const auto count                 = report.availableCount();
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
    state.inWorld        = rt.isInWorld();
    state.inServer       = rt.isInServer();
    state.leaveDone      = rt.isLeaveGameDone();
    state.networkReady   = rt.isPacketReplayReady() && !rt.isStopping();
    const auto sessionId = rt.worldSessionId();
    {
        std::lock_guard lock(ctx.mutex);
        state.guard = {ctx.generation, sessionId, dimension.localDimensionId};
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
    state.levelId    = world.levelId;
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
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto&      rt    = platform::android::AndroidGameRuntime::instance();
    const bool ready = rt.isPacketCaptureReady() && !rt.isStopping();
#else
    constexpr bool ready = false;
#endif
    std::unique_lock lock(ctx.mutex);
    if (ctx.released) return failure(ErrorCode::Rejected, "setPacketCaptureEnabled", "Context released");
    ctx.packetCaptureEnabled = enabled && ready;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    const bool active = ctx.packetCaptureEnabled && !ctx.capturePaused;
    lock.unlock();
    rt.setRecordingPacketsActive(active);
    if (ready) return okStatus();
#endif
    return unavailable("setPacketCaptureEnabled", "Packet capture hooks not ready");
}

Status setCapturePaused(Context& ctx, bool paused) {
    std::unique_lock lock(ctx.mutex);
    if (ctx.released) return failure(ErrorCode::Rejected, "setCapturePaused", "Context released");
    ctx.capturePaused = paused;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    const bool enabled = ctx.packetCaptureEnabled;
    lock.unlock();
    auto& rt = platform::android::AndroidGameRuntime::instance();
    rt.setRecordingPacketsActive(enabled && !paused && rt.isPacketCaptureReady() && !rt.isStopping());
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

Status setReplayIsolationState(Context& ctx, const ReplayIsolationState& state) {
    return onGameThread(ctx, "setReplayIsolationState", {}, [&](auto& rt) {
        rt.setReplayIsolation(state.active, state.joined, state.suppressServerSubTick);
        return okStatus();
    });
}

Status setSimulationPaused(Context& ctx, bool paused) {
    return onGameThread(ctx, "setSimulationPaused", {}, [&](auto& rt) -> Status {
        if (paused && !rt.hasIndependentClientTick())
            return unavailable("setSimulationPaused", "Independent ClientInstance::onTick unavailable");
        if (rt.anchors().ciMinecraftOff < 0 || !rt.anchors().mcSetSimTimePauseVa || !rt.status().updateHooked)
            return unavailable("setSimulationPaused");
        rt.setSimPaused(paused);
        return okStatus();
    });
}

Status setSimulationTimeScale(Context& ctx, float scale) {
    if (!std::isfinite(scale) || scale <= 0)
        return failure(ErrorCode::InvalidArgument, "setSimulationTimeScale", "Invalid scale");
    return onGameThread(ctx, "setSimulationTimeScale", {}, [&](auto& rt) -> Status {
        if (rt.anchors().ciMinecraftOff < 0 || !rt.anchors().mcSetSimTimeScaleVa || !rt.status().updateHooked)
            return unavailable("setSimulationTimeScale");
        rt.setSimTimeScale(scale);
        return okStatus();
    });
}

Status setLevelSimPaused(Context& ctx, bool paused) {
    return onGameThread(ctx, "setLevelSimPaused", {}, [&](auto& rt) -> Status {
        // With only Level::tick available, freezing the level could also stop seek delivery.
        if (paused && !rt.hasIndependentClientTick())
            return unavailable("setLevelSimPaused", "Client tick unavailable");
        if (!rt.anchors().hasLevelSimPauseHooks() || !rt.status().updateHooked || !rt.isInWorld())
            return unavailable("setLevelSimPaused");
        rt.setLevelSimPaused(paused);
        return okStatus();
    });
}

Status setExportTimelineActive(Context&, bool) { return unavailable("setExportTimelineActive"); }

Result<SubChunkRequestBatch> takeSubChunkRequests(Context& ctx) {
    return onGameThread<SubChunkRequestBatch>(ctx, "takeSubChunkRequests", {}, [](auto& rt) {
        return SubChunkRequestBatch{rt.subChunkRequestCount(), rt.takePendingSubChunkRequests()};
    });
}

Status
sendPacketToClient(Context& ctx, WorldGuard guard, std::uint32_t packetId, const std::uint8_t* data, std::size_t size) {
    if (packetId > 0xFFFFu || (!data && size))
        return failure(ErrorCode::InvalidArgument, "sendPacketToClient", "Invalid packet ID or payload");
    return onGameThread(ctx, "sendPacketToClient", guard, [&](auto& rt) -> Status {
        if (!rt.isPacketReplayReady()) return unavailable("sendPacketToClient", "Packet replay not ready");
        const std::string_view payload(data ? reinterpret_cast<const char*>(data) : "", size);
        if (packetId == ids::DimensionDataPacket) {
            std::string                 error;
            mc::WorldConfigurationStore config;
            if (!config.setDimensionDataPacket(payload, &error))
                return failure(ErrorCode::InvalidArgument, "sendPacketToClient", error.c_str());
            if (!rt.hasDimensionProfileBinding())
                return unavailable("sendPacketToClient", "Dimension profiles unavailable");
            if (!rt.applyDimensionDataPacketOnGameThread(payload))
                return failure(ErrorCode::Failed, "sendPacketToClient", "Dimension data injection failed");
            if (guard != currentGuard(ctx))
                return failure(ErrorCode::StaleSession, "sendPacketToClient", "World changed");
            std::lock_guard lock(ctx.mutex);
            ctx.worldConfig = std::move(config);
            return okStatus();
        }
        if (!rt.injectPacketOnGameThread(static_cast<std::uint16_t>(packetId), payload))
            return failure(ErrorCode::Failed, "sendPacketToClient", "Packet injection failed");
        return okStatus();
    });
}

Status releaseResources(Context& ctx) {
    std::shared_ptr<mc::AndroidProviderCallbacks> detached;
    std::unique_lock                              lock(ctx.mutex);
    if (ctx.ingress || !settledLocked(ctx) || !ctx.overlays.empty()) {
        return failure(ErrorCode::Busy, "releaseResources", "Context still in use");
    }
    detached.swap(ctx.bindings);
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    const bool cancelLaunch = bool(ctx.launch);
    const bool stopPackets  = ctx.packetCaptureEnabled;
#endif
    if (ctx.transition) ctx.transition->cancelled->store(true);
    ctx.transition.reset();
    ctx.launch.reset();
    ctx.visibility = {};
    ctx.packs      = {};
    ctx.recordingSession.reset();
    ctx.recordingWorld       = {};
    ctx.packetCaptureEnabled = false;
    ctx.capturePaused        = false;
    ctx.released             = true;
    ctx.worldConfig.reset();
    lock.unlock();
    (void)world::endRecordingSession(ctx, RecordingStopKind::Discarded);
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (cancelLaunch) platform::android::AndroidGameRuntime::instance().cancelPendingWorldLaunch();
    if (stopPackets) platform::android::AndroidGameRuntime::instance().setRecordingPacketsActive(false);
#endif
    return okStatus();
}

} // namespace client

namespace world {

constexpr char NoTerrain[]  = "Terrain reconstruction is not bound on Android";
constexpr char NoEntities[] = "Native entity sampling is not bound on Android";

Status beginRecordingSession(Context& ctx, const RecordingSessionInfo& session) {
    const auto      guard = currentGuard(ctx);
    std::lock_guard lock(ctx.mutex);
    if (ctx.released) return failure(ErrorCode::Rejected, "beginRecordingSession", "Context released");
    if (ctx.recordingSession && *ctx.recordingSession != session) {
        return failure(ErrorCode::Busy, "beginRecordingSession", "Another recording is active");
    }
    ctx.recordingSession = session;
    ctx.recordingWorld   = guard;
    return okStatus();
}

Status endRecordingSession(Context& ctx, RecordingStopKind) {
    std::scoped_lock lock(ctx.mutex, ctx.captureMutex, ctx.chunkMutex);
    ctx.recordingSession.reset();
    ctx.recordingWorld = {};
    ctx.snapshotStepper.invalidateCache();
    ctx.observerSync.invalidate();
    ctx.cameraSampler.resetCache();
    ctx.terrainCapture.clear();
    ctx.entityDelta.clear();
    ctx.chunkQueue.resetWorldState();
    return okStatus();
}

Result<std::optional<SerializedPacketData>> synthesizeItemRegistryPacket(Context& ctx, WorldGuard guard) {
    using Packet = std::optional<SerializedPacketData>;
    return onGameThread<Packet>(ctx, "synthesizeItemRegistryPacket", guard, [](auto& rt) -> Result<Packet> {
        auto packet = rt.latestItemRegistryPacket();
        if (packet && packet->packetId == ids::ItemRegistryPacket && mc::validateItemRegistryPacket(packet->payload))
            return packet;
        if (!rt.hasRegistryBinding())
            return unavailable("synthesizeItemRegistryPacket", "Registry capture unavailable");
        if (packet) return failure(ErrorCode::Failed, "synthesizeItemRegistryPacket", "Invalid cached item registry");
        return Packet{};
    });
}

namespace {
mc::TerrainReconstructCallbacks terrainCallbacks(auto& rt) {
    return {
        [&rt](int d, int x, int z) { return rt.hasResidentChunk(d, x, z); },
        [&rt](int d, int x, int z) { return rt.serializeLiveLevelChunkPacket(d, x, z); },
        [&rt](int d, int x, int z) { return rt.serializeLiveSubChunkPackets(d, x, z); }
    };
}

mc::SnapshotCaptureCallbacks snapshotCallbacks(auto& rt) {
    using Callbacks = mc::SnapshotCaptureCallbacks;
    auto terrain    = terrainCallbacks(rt);
    return {
        [&rt] { return rt.isInWorld() && !rt.isStopping(); },
        [&rt] {
            auto p = rt.readLivePose();
            return ActorPoseSample{
                p.x,
                p.y,
                p.z,
                p.yaw,
                p.pitch,
                p.fov,
                p.valid,
                p.hasPosition,
                p.hasRotation,
                p.hasFov,
                p.hasGrounded,
                p.onGround
            };
        },
        [&rt](int d) {
            bool degraded    = false;
            auto [low, high] = rt.readDimensionHeightRange(d, &degraded);
            return Callbacks::Range{low, high, rt.readDimensionTransitionSnapshot().dimensionName, degraded};
        },
        [&rt] {
            Callbacks::Packets packets;
            if (auto p = rt.latestStartGamePacket()) packets.push_back(std::move(*p));
            if (auto p = rt.latestItemRegistryPacket(); p && mc::validateItemRegistryPacket(p->payload))
                packets.push_back(std::move(*p));
            if (auto p = rt.latestDimensionDataPacket()) packets.push_back(std::move(*p));
            return packets;
        },
        [&rt](int d, int x, int z) { return rt.enumerateLoadedChunkColumns(d, x, z, 12); },
        std::move(terrain.serializeLevelChunk),
        std::move(terrain.serializeSubChunks),
        [&rt](int d, const LocalPlayerRemapData& spec) { return rt.captureLiveActorSpawnPackets(d, spec); },
        [&rt](const LocalPlayerRemapData& spec) { return rt.serializeLiveLocalPlayerPacket(spec); }
    };
}

Result<WorldSnapshotStepResult> stepSnapshot(
    Context&                        ctx,
    WorldGuard                      guard,
    const WorldSnapshotStepRequest& request,
    std::optional<bool>             rotationFinalPass
) {
    const char* name = rotationFinalPass ? "stepRotationWorldSnapshot" : "stepInitialWorldSnapshot";
    return onGameThread<WorldSnapshotStepResult>(ctx, name, guard, [&](auto& rt) -> Result<WorldSnapshotStepResult> {
        if (request.dimensionId != guard.dimensionId)
            return failure(ErrorCode::StaleSession, name, "Dimension mismatch");
        if (auto error = snapshotPrerequisite(rt)) return unavailable(name, error);
        auto            callbacks = snapshotCallbacks(rt);
        std::lock_guard lock(ctx.captureMutex);
        ctx.snapshotStepper.onSessionChanged(guard.sessionId);
        if (rotationFinalPass) return ctx.snapshotStepper.stepRotation(request, *rotationFinalPass, callbacks);
        return ctx.snapshotStepper.stepInitial(request, callbacks);
    });
}
} // namespace

Result<WorldSnapshotStepResult>
stepInitialWorldSnapshot(Context& ctx, WorldGuard guard, const WorldSnapshotStepRequest& request) {
    return stepSnapshot(ctx, guard, request, std::nullopt);
}
Status beginRotationWorldSnapshot(Context& ctx, WorldGuard guard, const WorldSnapshotStepRequest& request) {
    return onGameThread(ctx, "beginRotationWorldSnapshot", guard, [&](auto& rt) -> Status {
        if (request.dimensionId != guard.dimensionId)
            return failure(ErrorCode::StaleSession, "beginRotationWorldSnapshot", "Dimension mismatch");
        if (auto error = snapshotPrerequisite(rt)) return unavailable("beginRotationWorldSnapshot", error);
        std::lock_guard lock(ctx.captureMutex);
        ctx.snapshotStepper.onSessionChanged(guard.sessionId);
        if (!ctx.snapshotStepper.beginRotation(request))
            return failure(ErrorCode::Failed, "beginRotationWorldSnapshot", "Rotation rejected");
        return okStatus();
    });
}
Result<WorldSnapshotStepResult>
stepRotationWorldSnapshot(Context& ctx, WorldGuard guard, const WorldSnapshotStepRequest& request, bool finalPass) {
    return stepSnapshot(ctx, guard, request, finalPass);
}
Status discardRotationWorldSnapshot(Context& ctx) {
    std::lock_guard lock(ctx.captureMutex);
    ctx.snapshotStepper.discardRotation();
    return okStatus();
}
Status notifySnapshotCommitted(Context& ctx, const WorldSnapshotStepResult& snapshot) {
    std::scoped_lock lock(ctx.captureMutex, ctx.mutex);
    ctx.snapshotStepper.notifyCommitted(snapshot);
    ctx.cameraSampler.resetCache();
    return okStatus();
}
Status releaseSnapshotWorkers(Context& ctx) { return invalidateSnapshotCache(ctx); }
Status markSnapshotColumnsDirty(Context& ctx, std::uint16_t id, std::string_view payload) {
    std::scoped_lock lock(ctx.captureMutex, ctx.mutex);
    ctx.snapshotStepper.markColumnsDirtyFromPacket(id, payload, ctx.recordingWorld.dimensionId);
    return okStatus();
}
Status invalidateSnapshotCache(Context& ctx) {
    std::lock_guard lock(ctx.captureMutex);
    ctx.snapshotStepper.invalidateCache();
    return okStatus();
}
Status notifyWorldSessionChanged(Context& ctx, std::uint64_t sessionId) {
    const auto       dimension = currentGuard(ctx).dimensionId;
    std::scoped_lock lock(ctx.mutex, ctx.captureMutex, ctx.chunkMutex);
    ctx.snapshotStepper.onSessionChanged(sessionId);
    ctx.observerSync.invalidate();
    ctx.cameraSampler.resetCache();
    ctx.terrainCapture.clear();
    ctx.entityDelta.clear();
    ctx.chunkQueue.resetWorldState();
    ctx.worldConfig.reset();
    if (ctx.recordingSession && ctx.recordingWorld.sessionId != sessionId) {
        ctx.recordingWorld = {ctx.generation, sessionId, dimension};
    }
    return okStatus();
}
Status notifyDimensionChanged(Context& ctx, std::int32_t, std::int32_t dimensionId) {
    std::scoped_lock lock(ctx.mutex, ctx.captureMutex, ctx.chunkMutex);
    ctx.snapshotStepper.onDimensionChanged(dimensionId);
    ctx.observerSync.invalidate();
    ctx.cameraSampler.resetCache();
    ctx.terrainCapture.commitDimensionTransition(dimensionId);
    ctx.entityDelta.promoteStaged(dimensionId);
    ctx.chunkQueue.resetWorldState();
    if (ctx.recordingSession) ctx.recordingWorld.dimensionId = dimensionId;
    return okStatus();
}

Result<TerrainCaptureOutput> handleTerrainCapturePacket(
    Context&                    ctx,
    std::uint16_t               id,
    std::string_view            payload,
    std::optional<std::int32_t> staged
) {
    mc::TerrainReconstructCallbacks callbacks;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto& rt = platform::android::AndroidGameRuntime::instance();
    // A network-thread observation may enqueue keys, but only a game tick can read the column.
    if (rt.isOnGameThread() && rt.isInWorld() && rt.hasWorldSnapshotBinding()) callbacks = terrainCallbacks(rt);
#endif
    std::lock_guard lock(ctx.captureMutex);
    if (staged) ctx.terrainCapture.stageDimensionTransition(*staged);
    return ctx.terrainCapture.handleTerrainCapturePacket(id, payload, callbacks);
}
Result<TerrainCaptureOutput> drainReconstructedTerrain(Context& ctx) {
    const auto guard = currentGuard(ctx);
    return onGameThread<TerrainCaptureOutput>(
        ctx,
        "drainReconstructedTerrain",
        guard,
        [&](auto& rt) -> Result<TerrainCaptureOutput> {
            if (!rt.hasWorldSnapshotBinding() || !rt.hasChunkSourceBinding())
                return unavailable("drainReconstructedTerrain", NoTerrain);
            std::lock_guard lock(ctx.captureMutex);
            return ctx.terrainCapture.drainReconstructed(guard.dimensionId, terrainCallbacks(rt));
        }
    );
}
Status stageTerrainDimensionTransition(Context& ctx, std::int32_t target) {
    std::lock_guard lock(ctx.captureMutex);
    ctx.terrainCapture.stageDimensionTransition(target);
    return okStatus();
}
Status abortTerrainDimensionStaging(Context& ctx) {
    std::lock_guard lock(ctx.captureMutex);
    ctx.terrainCapture.abortDimensionStaging();
    return okStatus();
}
Status commitTerrainDimensionTransition(Context& ctx, std::int32_t confirmed) {
    std::lock_guard lock(ctx.captureMutex);
    ctx.terrainCapture.commitDimensionTransition(confirmed);
    return okStatus();
}
Status clearTerrainCapture(Context& ctx) {
    std::lock_guard lock(ctx.captureMutex);
    ctx.terrainCapture.clear();
    return okStatus();
}

Status observePacketForEntityUpdates(
    Context&                    ctx,
    std::uint16_t               id,
    std::string_view            payload,
    std::int32_t                dimension,
    const LocalPlayerRemapData& remap,
    std::optional<std::int32_t> staged
) {
    std::lock_guard lock(ctx.mutex);
    ctx.entityDelta.observePacket(id, payload, dimension, remap, staged);
    return okStatus();
}
Status promoteStagedEntityUpdates(Context& ctx, std::int32_t confirmed) {
    std::lock_guard lock(ctx.mutex);
    ctx.entityDelta.promoteStaged(confirmed);
    return okStatus();
}
Status discardStagedEntityUpdates(Context& ctx, std::optional<std::int32_t> only) {
    std::lock_guard lock(ctx.mutex);
    ctx.entityDelta.discardStaged(only);
    return okStatus();
}
Status clearEntitySamplingCaches(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    ctx.entityDelta.clear();
    return okStatus();
}
Result<RecordingTickDeltaData> drainPersistentEntityUpdates(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    return ctx.entityDelta.drainPersistentUpdates();
}
Result<RecordingTickDeltaData> collectLiveEntityDelta(
    Context&                    ctx,
    WorldGuard                  guard,
    const ActorPoseSample*      pinned,
    const LocalPlayerRemapData& remap
) {
    return onGameThread<RecordingTickDeltaData>(
        ctx,
        "collectLiveEntityDelta",
        guard,
        [&](auto& rt) -> Result<RecordingTickDeltaData> {
            if (!rt.hasActorEnumerationBinding()) return unavailable("collectLiveEntityDelta", NoEntities);
            auto            actors = rt.enumerateLiveActorsOnGameThread(guard.dimensionId);
            std::lock_guard lock(ctx.mutex);
            return ctx.entityDelta.collectDelta(actors, guard.dimensionId, pinned, remap);
        }
    );
}

Status launchReplayWorld(Context& ctx, const LaunchWorldRequest& request) {
    return onGameThread(ctx, "launchReplayWorld", {}, [&](auto& rt) -> Status {
        if (request.usePersistentChunks) return unavailable("launchReplayWorld", "Persistent chunks unsupported");
        if (rt.isInWorld() || rt.isInServer() || launchWorldStatus(ctx).outcome == LaunchWorldOutcome::Pending)
            return failure(ErrorCode::Busy, "launchReplayWorld", "World or launch already active");
        if (!core::replay::isReplayWorldId(request.levelId))
            return failure(ErrorCode::InvalidArgument, "launchReplayWorld", "Invalid replay level ID");
        std::string                                  error;
        auto                                         cached = rt.latestDimensionDataPacket();
        std::optional<core::replay::ReplayWorldSpec> spec;
        {
            std::lock_guard lock(ctx.mutex);
            if (cached && ctx.worldConfig.dimensionDataPacket().empty())
                ctx.worldConfig.setDimensionDataPacket(cached->payload);
            spec = ctx.worldConfig.buildReplayWorldSpec(request, &error);
        }
        if (!spec) return failure(ErrorCode::InvalidArgument, "launchReplayWorld", error.c_str());
        spec->initialDimensionId = request.initialDimensionId;
        if (!rt.canLaunchReplayWorld()) return unavailable("launchReplayWorld");
        auto launch    = std::make_shared<ReplayLaunch>();
        launch->status = {LaunchWorldOutcome::Pending, {}, request.levelId};
        {
            std::lock_guard lock(ctx.mutex);
            ctx.launch = launch;
        }
        rt.launchReplayWorldAsync(request.levelId, std::move(*spec), [launch](bool ok, std::string error) {
            std::lock_guard lock(launch->mutex);
            launch->status.outcome = ok ? LaunchWorldOutcome::Ready : LaunchWorldOutcome::Failed;
            launch->status.error   = std::move(error);
        });
        std::lock_guard lock(launch->mutex);
        if (launch->status.outcome == LaunchWorldOutcome::Failed)
            return failure(ErrorCode::Failed, "launchReplayWorld", launch->status.error.c_str());
        return okStatus();
    });
}

LaunchWorldStatus launchWorldStatus(Context& ctx) {
    std::lock_guard contextLock(ctx.mutex);
    if (!ctx.launch) return {};
    std::lock_guard lock(ctx.launch->mutex);
    return ctx.launch->status;
}

Status cancelWorldLaunch(Context& ctx) {
    return onGameThread(ctx, "cancelWorldLaunch", {}, [&](auto& rt) {
        std::unique_lock lock(ctx.mutex);
        auto             launch = std::move(ctx.launch);
        lock.unlock();
        if (launch) rt.cancelPendingWorldLaunch();
        return okStatus();
    });
}

Status deleteReplayWorld(Context& ctx, std::string_view levelId) {
    return onGameThread(ctx, "deleteReplayWorld", {}, [&](auto& rt) -> Status {
        if (!core::replay::isReplayWorldId(levelId))
            return failure(ErrorCode::InvalidArgument, "deleteReplayWorld", "Invalid replay level ID");
        if (rt.isInWorld() || rt.isInServer() || !rt.isLeaveGameDone())
            return failure(ErrorCode::Busy, "deleteReplayWorld", "World still active");
        auto root = rt.worldsRootPath();
        if (root.empty() || !rt.status().updateHooked) return unavailable("deleteReplayWorld");
        rt.deleteWorldAsync(std::string(levelId), std::move(root));
        return okStatus();
    });
}

Status leaveReplayWorld(Context& ctx, WorldGuard guard) {
    return onGameThread(ctx, "leaveReplayWorld", guard, [&](auto& rt) -> Status {
        if (!rt.anchors().ciRequestLeaveGameAsyncVa || !rt.status().updateHooked)
            return unavailable("leaveReplayWorld");
        {
            std::lock_guard lock(ctx.mutex);
            if (ctx.transition) ctx.transition->cancelled->store(true);
            ctx.transition.reset();
            ctx.launch.reset();
        }
        rt.requestLeaveGameAsync();
        return okStatus();
    });
}

Status changeDimension(Context& ctx, WorldGuard guard, const DimensionChangeRequest& request) {
    return onGameThread(ctx, "changeDimension", guard, [&](auto& rt) -> Status {
        if (!rt.canChangeDimension()) return unavailable("changeDimension");
        const auto& pos = request.spawnPos;
        if (request.targetDimensionId < 0 || !std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z))
            return failure(ErrorCode::InvalidArgument, "changeDimension", "Invalid dimension or position");
        auto transition        = std::make_shared<ReplayTransition>();
        transition->generation = nextGeneration();
        transition->sessionId  = guard.sessionId;
        transition->target     = request.targetDimensionId;
        {
            std::lock_guard lock(ctx.mutex);
            if (ctx.transition) ctx.transition->cancelled->store(true);
            ctx.transition = transition;
        }
        ports::DimensionTeleportRequest teleport;
        teleport.generation              = transition->generation;
        teleport.targetDimensionId       = transition->target;
        teleport.relocateWithinDimension = guard.dimensionId == transition->target;
        teleport.cancellation.state      = transition->cancelled;
        teleport.targetPose = ports::LivePose{.x = pos.x, .y = pos.y, .z = pos.z, .valid = true, .hasPosition = true};
        rt.requestDimensionTeleport(std::move(teleport), [transition](ports::DimensionTeleportResult result) {
            if (result.generation != transition->generation || transition->cancelled->load()) return;
            if (result.status == ports::DimensionTeleportStatus::Succeeded) transition->dispatched.store(true);
            else transition->failed.store(true);
        });
        if (transition->failed.load()) return failure(ErrorCode::Failed, "changeDimension", "Teleport rejected");
        return okStatus();
    });
}

DimensionChangeStatus dimensionChangeStatus(Context& ctx) {
    std::unique_lock lock(ctx.mutex);
    const auto       change = ctx.transition;
    lock.unlock();
    if (!change) return {};
    const auto            session = client::sessionState(ctx);
    DimensionChangeStatus result;
    result.generation        = change->generation;
    result.targetDimensionId = change->target;
    result.failed            = change->failed.load() || session.guard.sessionId != change->sessionId;
    if (result.failed) result.error = "Dimension change failed or session expired";
    result.waitingForAck = !result.failed && session.waitingForDimensionAck;
    result.completed =
        !result.failed && change->dispatched.load() && session.worldReady && session.dimensionId == change->target;
    result.pending = !result.completed && !result.failed;
    return result;
}

Status retryDimensionChangeAck(Context& ctx, WorldGuard guard) {
    return onGameThread(ctx, "retryDimensionChangeAck", guard, [](auto& rt) -> Status {
        if (!rt.sendDimensionChangeAck())
            return failure(ErrorCode::Failed, "retryDimensionChangeAck", "Acknowledgement failed");
        return okStatus();
    });
}

Status cancelDimensionChange(Context& ctx) {
    return onGameThread(ctx, "cancelDimensionChange", {}, [&](auto&) {
        std::lock_guard lock(ctx.mutex);
        if (ctx.transition) ctx.transition->cancelled->store(true);
        ctx.transition.reset();
        return okStatus();
    });
}

Status applyPersistentBlockUpdates(
    Context&                                      ctx,
    WorldGuard                                    guard,
    std::int32_t                                  dimensionId,
    const std::vector<PersistentBlockUpdateData>& updates
) {
    return onGameThread(ctx, "applyPersistentBlockUpdates", guard, [&](auto& rt) -> Status {
        if (dimensionId < 0 || dimensionId != guard.dimensionId)
            return failure(ErrorCode::StaleSession, "applyPersistentBlockUpdates", "Dimension mismatch");
        if (!rt.hasPersistentBlockHooks()) return unavailable("applyPersistentBlockUpdates");
        core::format::PersistentBlockUpdates batch;
        batch.dimensionId = dimensionId;
        batch.entries.reserve(updates.size());
        for (const auto& u : updates) batch.entries.push_back({u.x, u.y, u.z, u.layer, u.blockNbt});
        const auto result = rt.applyPersistentBlockUpdatesOnGameThread(batch);
        if (result.applied != updates.size())
            return failure(ErrorCode::Failed, "applyPersistentBlockUpdates", "Incomplete block write");
        return okStatus();
    });
}

Status applyPersistentItemUpdate(
    Context&                        ctx,
    WorldGuard                      guard,
    std::int32_t                    dimensionId,
    const PersistentItemUpdateData& update
) {
    return onGameThread(ctx, "applyPersistentItemUpdate", guard, [&](auto& rt) -> Status {
        if (dimensionId < 0 || dimensionId != guard.dimensionId)
            return failure(ErrorCode::StaleSession, "applyPersistentItemUpdate", "Dimension mismatch");
        if (!rt.hasPersistentItemHooks()) return unavailable("applyPersistentItemUpdate");
        const core::format::PersistentItemUpdateEntry entry{
            update.actorUniqueId,
            update.actorRuntimeId,
            static_cast<core::format::PersistentItemSlotKind>(update.slot),
            update.wasNonEmpty,
            update.itemNbt
        };
        if (!rt.applyPersistentItemUpdateOnGameThread(entry))
            return failure(ErrorCode::Failed, "applyPersistentItemUpdate", "Item write failed");
        return okStatus();
    });
}

Status applyEntityMoveSample(Context& ctx, WorldGuard guard, const EntityMoveSampleData& sample) {
    return onGameThread(ctx, "applyEntityMoveSample", guard, [&](auto& rt) -> Status {
        if (!mc::isValidMoveSample(sample))
            return failure(ErrorCode::InvalidArgument, "applyEntityMoveSample", "Invalid move");
        if (!rt.anchors().levelFetchEntityVa) return unavailable("applyEntityMoveSample", "Actor lookup unavailable");
        if (!rt.applyEntityMoveSampleOnGameThread(sample))
            return failure(ErrorCode::Failed, "applyEntityMoveSample", "Actor move failed");
        return okStatus();
    });
}

namespace {
mc::ChunkDispatchHooks chunkHooks(auto& rt) {
    return {
        [&rt](int d, int x, int z) { return rt.hasResidentChunk(d, x, z); },
        [&rt](std::uint16_t id, std::string_view payload) { return rt.injectPacketOnGameThread(id, payload); },
        [&rt](int d, int x, int z, std::int8_t y) { return rt.notifySubChunkRequestManager(d, x, z, y); },
        [&rt](int d, int x, int z) { return rt.markChunkDirty(d, x, z); }
    };
}
} // namespace

Status enqueueNativeSubChunkInjection(
    Context&                          ctx,
    WorldGuard                        guard,
    std::int32_t                      dimension,
    std::vector<SerializedPacketData> packets,
    bool                              snapshot
) {
    constexpr auto name = "enqueueNativeSubChunkInjection";
    return onGameThread(ctx, name, guard, [&](auto& rt) -> Status {
        if (guard.dimensionId != dimension) return failure(ErrorCode::StaleSession, name, "Dimension mismatch");
        if (auto error = chunkPrerequisite(rt)) return unavailable(name, error);
        std::lock_guard lock(ctx.chunkMutex);
        if (ctx.chunkGuard != guard) ctx.chunkQueue.cancel();
        ctx.chunkGuard = guard;
        if (!ctx.chunkQueue.enqueue(dimension, std::move(packets), snapshot))
            return failure(ErrorCode::InvalidArgument, name, "Invalid chunk packet batch");
        return okStatus();
    });
}
ChunkDrainStatus drainNativeChunkInjection(Context& ctx, std::optional<std::int64_t> deadline, bool exportSeek) {
    WorldGuard guard;
    {
        std::lock_guard lock(ctx.chunkMutex);
        if (ctx.chunkQueue.isSettled()) return ChunkDrainStatus::Idle;
        guard = ctx.chunkGuard;
    }
    auto result = onGameThread<ChunkDrainStatus>(ctx, "drainNativeChunkInjection", guard, [&](auto& rt) {
        if (chunkPrerequisite(rt)) return ChunkDrainStatus::Failed;
        std::lock_guard lock(ctx.chunkMutex);
        if (guard != ctx.chunkGuard) return ChunkDrainStatus::Failed;
        return ctx.chunkQueue.drain(deadline, exportSeek, system::steadyNowNs(ctx), chunkHooks(rt));
    });
    return isOk(result) ? std::get<ChunkDrainStatus>(result) : ChunkDrainStatus::Failed;
}
bool chunkInjectionHoldsReplay(Context& ctx) {
    std::lock_guard lock(ctx.chunkMutex);
    return ctx.chunkQueue.holdsReplay();
}
bool isChunkInjectionSettled(Context& ctx) {
    std::lock_guard lock(ctx.chunkMutex);
    return ctx.chunkQueue.isSettled();
}
Status flushNativeLandingChunks(Context& ctx, WorldGuard guard) {
    return onGameThread(ctx, "flushNativeLandingChunks", guard, [&](auto& rt) -> Status {
        if (auto error = chunkPrerequisite(rt)) return unavailable("flushNativeLandingChunks", error);
        std::lock_guard lock(ctx.chunkMutex);
        if (!ctx.chunkQueue.isSettled() && guard != ctx.chunkGuard)
            return failure(ErrorCode::StaleSession, "flushNativeLandingChunks", "Chunk queue expired");
        if (!ctx.chunkQueue.flushLanding(guard.dimensionId, chunkHooks(rt)))
            return failure(ErrorCode::Failed, "flushNativeLandingChunks", "Chunk refresh failed");
        return okStatus();
    });
}
Status cancelNativeChunkInjection(Context& ctx) {
    std::lock_guard lock(ctx.chunkMutex);
    ctx.chunkQueue.cancel();
    return okStatus();
}
Status resetReplayWorldState(Context& ctx) {
    std::scoped_lock lock(ctx.chunkMutex, ctx.mutex);
    ctx.chunkQueue.resetWorldState();
    ctx.observerSync.invalidate();
    ctx.worldConfig.reset();
    return okStatus();
}
Status holdItemUseBetweenTicks(Context&, WorldGuard) { return unavailable("holdItemUseBetweenTicks"); }
Status setSeekBulkCatchUp(Context& ctx, bool active) {
    std::lock_guard lock(ctx.chunkMutex);
    ctx.chunkQueue.setSeekBulkCatchUp(active);
    return okStatus();
}
Status injectSubChunk(Context& ctx, WorldGuard guard, const SubChunkPayload& payload) {
    return onGameThread(ctx, "injectSubChunk", guard, [&](auto& rt) -> Status {
        if (payload.dimensionId != guard.dimensionId)
            return failure(ErrorCode::StaleSession, "injectSubChunk", "Dimension mismatch");
        std::string error;
        if (!mc::validateSubChunkPayload(payload, &error))
            return failure(ErrorCode::InvalidArgument, "injectSubChunk", error.c_str());
        if (auto reason = chunkPrerequisite(rt)) return unavailable("injectSubChunk", reason);
        if (!rt.hasSubChunkDirectHooks()) return unavailable("injectSubChunk", "Direct subchunk hooks unavailable");
        if (!rt.hasResidentChunk(payload.dimensionId, payload.chunkX, payload.chunkZ))
            return unavailable("injectSubChunk", "Chunk is not resident");
        if (!rt.applyNativeSubChunkPayload(payload))
            return failure(ErrorCode::Failed, "injectSubChunk", "Subchunk injection failed");
        return okStatus();
    });
}

Status notifySubChunkRequestManager(Context& ctx, WorldGuard guard, std::int32_t x, std::int32_t z, std::int8_t y) {
    return onGameThread(ctx, "notifySubChunkRequestManager", guard, [&](auto& rt) -> Status {
        if (auto error = chunkPrerequisite(rt)) return unavailable("notifySubChunkRequestManager", error);
        if (!rt.notifySubChunkRequestManager(guard.dimensionId, x, z, y))
            return failure(ErrorCode::Failed, "notifySubChunkRequestManager", "Subchunk notification failed");
        return okStatus();
    });
}

Status markChunkDirty(Context& ctx, WorldGuard guard, std::int32_t x, std::int32_t z) {
    return onGameThread(ctx, "markChunkDirty", guard, [&](auto& rt) -> Status {
        if (auto error = chunkPrerequisite(rt)) return unavailable("markChunkDirty", error);
        if (!rt.markChunkDirty(guard.dimensionId, x, z))
            return failure(ErrorCode::Failed, "markChunkDirty", "Chunk refresh failed");
        return okStatus();
    });
}
Result<LiveWorldSnapshot> captureLiveWorldSnapshot(Context& ctx, WorldGuard guard) {
    constexpr auto name = "captureLiveWorldSnapshot";
    return onGameThread<LiveWorldSnapshot>(ctx, name, guard, [&](auto& rt) -> Result<LiveWorldSnapshot> {
        if (auto error = snapshotPrerequisite(rt)) return unavailable(name, error);
        LiveWorldSnapshot live;
        live.guard                   = guard;
        auto callbacks               = snapshotCallbacks(rt);
        callbacks.captureActorSpawns = [&](int dim, const LocalPlayerRemapData&) {
            live.actors = rt.enumerateLiveActorsOnGameThread(dim);
            return mc::SnapshotCaptureCallbacks::Packets{};
        };
        // Keep one-shot reads independent of the recorder's pending rotation and commit cache.
        WorldSnapshotStepRequest request;
        request.finishNow         = true;
        request.dimensionId       = guard.dimensionId;
        request.session.sessionId = guard.sessionId;
        const auto step           = mc::SnapshotStepper{}.stepInitial(request, callbacks);
        if (guard != currentGuard(ctx)) return failure(ErrorCode::StaleSession, name, "World changed during capture");
        if (step.status != WorldSnapshotStatus::Ready) {
            const auto code = step.status == WorldSnapshotStatus::Failed ? ErrorCode::Failed : ErrorCode::Busy;
            return failure(code, name, step.error.empty() ? "Snapshot incomplete" : step.error.c_str());
        }
        // Android carries block properties inside StartGame, without a separate block registry packet.
        for (const auto& packet : step.configurationPackets) {
            const auto& bytes = packet.payload;
            if (packet.packetId == ids::StartGame) live.startGameBytes.assign(bytes.begin(), bytes.end());
            if (packet.packetId == ids::ItemRegistryPacket) live.itemRegistryBytes.assign(bytes.begin(), bytes.end());
        }
        platform::android::AndroidNativePacketCodec codec;
        for (const auto& packet : step.subChunkPackets) {
            ports::DecodedSubChunkPacket decoded;
            if (!codec.parseSubChunkPacket(packet.payload, decoded) || decoded.dimension != guard.dimensionId
                || decoded.cacheEnabled || decoded.entries.empty())
                return failure(ErrorCode::Failed, name, "Invalid captured SubChunk packet");
            for (const auto& entry : decoded.entries) {
                if (entry.result != ports::kSubChunkResultSuccess || !entry.serializedSubChunk
                    || entry.serializedSubChunk->empty() || !std::in_range<std::int8_t>(entry.coord.y))
                    return failure(ErrorCode::Failed, name, "Invalid captured SubChunk entry");
                auto& sub       = live.subChunks.emplace_back();
                sub.dimensionId = decoded.dimension;
                sub.chunkX      = entry.coord.x;
                sub.chunkZ      = entry.coord.z;
                sub.subChunkY   = static_cast<std::int8_t>(entry.coord.y);
                sub.serializedBytes.assign(entry.serializedSubChunk->begin(), entry.serializedSubChunk->end());
                if (const auto& map = entry.heightMapData) sub.heightMapBytes.assign(map->begin(), map->end());
            }
        }
        if (guard != currentGuard(ctx)) return failure(ErrorCode::StaleSession, name, "World changed during capture");
        return live;
    });
}

Result<std::vector<LiveActorSnapshot>> enumerateLiveActors(Context& ctx, WorldGuard guard) {
    return onGameThread<std::vector<LiveActorSnapshot>>(ctx, "enumerateLiveActors", guard, [&](auto& rt) {
        if (rt.hasActorEnumerationBinding()) return rt.enumerateLiveActorsOnGameThread(guard.dimensionId);
        std::vector<LiveActorSnapshot> actors;
        for (const auto& entity : rt.queryWorldEntities()) {
            auto& actor                   = actors.emplace_back();
            actor.dimensionId             = guard.dimensionId;
            actor.position                = {entity.x, entity.y, entity.z};
            actor.displayName             = entity.label;
            actor.isPlayer                = entity.player;
            const std::string_view choice = entity.choice;
            if (choice.starts_with("entity:")) {
                const auto* end    = choice.data() + choice.size();
                const auto  parsed = std::from_chars(choice.data() + 7, end, actor.uniqueId);
                if (parsed.ec != std::errc{} || parsed.ptr != end) actor.uniqueId = 0;
            }
        }
        return actors;
    });
}

Status resetEntityInterpolation(Context& ctx, WorldGuard guard, std::uint64_t runtimeId) {
    return onGameThread(ctx, "resetEntityInterpolation", guard, [&](auto& rt) -> Status {
        if (!runtimeId || runtimeId == std::numeric_limits<std::uint64_t>::max())
            return failure(ErrorCode::InvalidArgument, "resetEntityInterpolation", "Invalid runtime ID");
        if (!rt.anchors().levelGetRuntimeEntityVa)
            return unavailable("resetEntityInterpolation", "Actor lookup unavailable");
        if (!rt.resetEntityInterpolationOnGameThread(runtimeId))
            return failure(ErrorCode::Failed, "resetEntityInterpolation", "Interpolation reset failed");
        return okStatus();
    });
}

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

Status setCameraOverride(Context& ctx, WorldGuard guard, const CameraPose& pose) {
    return onGameThread(ctx, "setCameraOverride", guard, [&](auto& rt) -> Status {
        if (!rt.anchors().hasCoreCameraHooks() || !rt.isCameraRenderInstalled() || pose.roll != 0.0f)
            return unavailable("setCameraOverride");
        const auto& p = pose.position;
        if (!pose.valid || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) || !std::isfinite(pose.yaw)
            || !std::isfinite(pose.pitch) || !std::isfinite(pose.fov))
            return failure(ErrorCode::InvalidArgument, "setCameraOverride", "Invalid pose");
        rt.setCameraOverride(true, p.x, p.y, p.z, pose.yaw, pose.pitch, pose.fov);
        return okStatus();
    });
}
Status clearCameraOverride(Context& ctx, WorldGuard guard) {
    return onGameThread(ctx, "clearCameraOverride", guard, [&](auto& rt) {
        rt.clearCameraOverride();
        std::lock_guard lock(ctx.mutex);
        ctx.observerSync.invalidate();
        return okStatus();
    });
}
Result<CameraPose> captureClientCamera(Context& ctx, WorldGuard guard) {
    return onGameThread<CameraPose>(ctx, "captureClientCamera", guard, [](auto& rt) -> Result<CameraPose> {
        auto pose = rt.captureClientCamera();
        if (!pose || !pose->valid) return unavailable("captureClientCamera", "Free camera pose unavailable");
        return *pose;
    });
}
Result<core::model::Vec3>
clipCameraRay(Context& ctx, WorldGuard guard, core::model::Vec3 anchor, core::model::Vec3 target) {
    return onGameThread<core::model::Vec3>(ctx, "clipCameraRay", guard, [&](auto& rt) -> Result<core::model::Vec3> {
        const auto clipped = rt.clipCameraRay({anchor.x, anchor.y, anchor.z}, {target.x, target.y, target.z});
        if (!clipped) return unavailable("clipCameraRay");
        return core::model::Vec3{clipped->x, clipped->y, clipped->z};
    });
}
Status setObserverPosition(Context& ctx, WorldGuard guard, const CameraPose& pose) {
    return onGameThread(ctx, "setObserverPosition", guard, [&](auto& rt) -> Status {
        const auto& p = pose.position;
        if (!pose.valid || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) || !std::isfinite(pose.yaw)
            || !std::isfinite(pose.pitch) || !std::isfinite(pose.roll) || !(pose.fov > 1.f && pose.fov < 179.f)
            || guard.dimensionId < 0 || std::abs(p.x) > 30000016.f || std::abs(p.z) > 30000016.f)
            return failure(ErrorCode::InvalidArgument, "setObserverPosition", "Invalid observer pose or dimension");
        if (!rt.anchors().hasCoreCameraHooks() || !rt.isCameraRenderInstalled() || pose.roll != 0.f)
            return unavailable("setObserverPosition", "Camera override unavailable");
        std::optional<mc::ObserverSyncPlan> plan;
        {
            std::lock_guard lock(ctx.mutex);
            plan = ctx.observerSync.planSync(pose, guard.sessionId, guard.dimensionId);
            if (plan) ctx.observerGeneration = plan->generation;
        }
        // Native sync also sets the override and resets correction. A stationary camera may still rotate.
        if (!plan) {
            rt.setCameraOverride(true, p.x, p.y, p.z, pose.yaw, pose.pitch, pose.fov);
            return okStatus();
        }
        const bool      synced = rt.syncObserverPosition(pose, guard.sessionId, guard.dimensionId);
        std::lock_guard lock(ctx.mutex);
        if (!ctx.observerSync.isCurrent(plan->generation))
            return failure(ErrorCode::StaleSession, "setObserverPosition", "Observer sync superseded");
        if (!synced) {
            ctx.observerSync.invalidate();
            return unavailable("setObserverPosition", "Observer synchronization failed");
        }
        (void)ctx.observerSync.markCorrectionApplied(plan->generation);
        return okStatus();
    });
}
Status setThirdPerson(Context& ctx, WorldGuard guard, bool enabled) {
    return onGameThread(ctx, "setThirdPerson", guard, [&](auto& rt) -> Status {
        const auto& a = rt.anchors();
        if (a.ciOptionsOff < 0 || (a.optionsSetPlayerViewPerspectiveSlot < 0 && !a.optionsSetPlayerViewPerspectiveVa)
            || !rt.status().updateHooked)
            return unavailable("setThirdPerson");
        rt.setThirdPerson(enabled);
        return okStatus();
    });
}
Status setFollowPresentation(Context&, WorldGuard, const FollowPresentationState&) {
    return unavailable("setFollowPresentation");
}
Status setParticlesHidden(Context&, WorldGuard, bool) {
    return unavailable("setParticlesHidden", "Particle hiding hook unavailable");
}
Status clearParticles(Context& ctx, WorldGuard guard) {
    return onGameThread(ctx, "clearParticles", guard, [](auto& rt) -> Status {
        if (!rt.anchors().hasParticleClearHooks()) return unavailable("clearParticles");
        rt.clearReplayParticlesOnGameThread();
        return okStatus();
    });
}
Status      setParticleAgingPaused(Context&, WorldGuard, bool) { return unavailable("setParticleAgingPaused"); }
ScreenState queryScreenState(Context&) {
    ScreenState state;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    state.screenName = platform::android::AndroidGameRuntime::instance().currentTopScreen();
    state.open       = !state.screenName.empty() && state.screenName != "hud_screen";
#endif
    return state;
}
Status setScreenPreviewActive(Context&, bool) { return unavailable("setScreenPreviewActive"); }
Status setEntityVisibility(Context& ctx, WorldGuard guard, std::uint64_t runtimeId, bool visible) {
    return onGameThread(ctx, "setEntityVisibility", guard, [&](auto& rt) -> Status {
        if (!rt.isEntityRenderHooksInstalled()) return unavailable("setEntityVisibility");
        std::optional<std::int64_t> id;
        const auto                  identity = rt.readLocalIdentity();
        if (runtimeId == core::protocol::kRecordedPlayerRuntimeId) id = core::protocol::kRecordedPlayerUniqueId;
        else if (identity.worldSessionId == guard.sessionId && identity.runtimeId == runtimeId) id = identity.uniqueId;
        else if (auto bindings = bindingsOf(ctx); bindings && bindings->resolveActorUniqueId)
            id = bindings->resolveActorUniqueId(runtimeId);
        if (!id || !*id || *id == -1) return unavailable("setEntityVisibility", "Actor identity unavailable");
        if (ctx.visibilityGuard != guard) ctx.visibility = {};
        ctx.visibilityGuard = guard;
        if (visible) ctx.visibility.hiddenUniqueIds.erase(*id);
        else ctx.visibility.hiddenUniqueIds.insert(*id);
        rt.setEntityVisibility(ctx.visibility);
        return okStatus();
    });
}
Status clearEntityVisibility(Context& ctx) {
    return onGameThread(ctx, "clearEntityVisibility", {}, [&](auto& rt) {
        ctx.visibility = {};
        rt.clearEntityVisibility();
        return okStatus();
    });
}
namespace {
Result<CameraPose> readPose(Context& ctx, WorldGuard guard, const char* primitive) {
    const auto current = currentGuard(ctx);
    {
        std::lock_guard lock(ctx.mutex);
        if (ctx.released || guard != current) return failure(ErrorCode::StaleSession, primitive, "World guard expired");
    }
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    const auto& rt = platform::android::AndroidGameRuntime::instance();
    if (!rt.anchors().hasCoreCameraHooks()) return unavailable(primitive, "Core camera anchors missing");
    const auto pose = rt.readLivePose();
    if (guard != currentGuard(ctx)) return failure(ErrorCode::StaleSession, primitive, "World guard expired");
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
int localViewSampleRate(Context&) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    return platform::android::AndroidGameRuntime::instance().localViewSampleRate();
#else
    return 0;
#endif
}
Result<std::optional<RecordingCameraSample>>
captureRecordingCameraSample(Context& ctx, WorldGuard guard, const CameraPose* pinned) {
    using Sample = std::optional<RecordingCameraSample>;
    return onGameThread<Sample>(ctx, "captureRecordingCameraSample", guard, [&](auto& rt) -> Result<Sample> {
        const auto raw  = rt.captureClientCamera();
        const auto live = readPose(ctx, guard, "captureRecordingCameraSample");
        if (const auto* error = errorOf(live)) return *error;
        if (!raw || !raw->valid) return Sample{};
        std::lock_guard lock(ctx.mutex);
        return ctx.cameraSampler.sample(raw->position, raw->fov, std::get<CameraPose>(live), pinned);
    });
}
Status resetRecordingCameraSampleCache(Context& ctx) {
    std::lock_guard lock(ctx.mutex);
    ctx.cameraSampler.resetCache();
    return okStatus();
}
Status resetMovementCorrection(Context& ctx, WorldGuard guard) {
    return onGameThread(ctx, "resetMovementCorrection", guard, [&](auto& rt) -> Status {
        std::unique_lock lock(ctx.mutex);
        const auto       generation = ctx.observerGeneration;
        lock.unlock();
        if (!rt.resetMovementCorrection())
            return unavailable("resetMovementCorrection", "Observer components unavailable");
        lock.lock();
        (void)ctx.observerSync.markCorrectionApplied(generation);
        return okStatus();
    });
}
Status setInputAuthority(Context&, const InputAuthorityState&) { return unavailable("setInputAuthority"); }
Status releaseInputForFocusLoss(Context&) { return okStatus(); }
Status setForceHideHud(Context& ctx, bool hidden) {
    return onGameThread(ctx, "setForceHideHud", {}, [&](auto& rt) -> Status {
        if (hidden && !rt.status().optionsGetHideHudHooked) return unavailable("setForceHideHud");
        rt.setForceHideHud(hidden);
        return okStatus();
    });
}

Status setSceneVisibility(Context&, WorldGuard, const core::model::SceneVisibility&) {
    return unavailable("setSceneVisibility");
}

Status setSubjectHidden(Context& ctx, WorldGuard guard, std::uint64_t runtimeId, bool hidden) {
    auto result = setEntityVisibility(ctx, guard, runtimeId, !hidden);
    if (auto* error = std::get_if<Error>(&result)) error->primitive = "setSubjectHidden";
    return result;
}

Status setObserverSkinAndHud(Context&, WorldGuard, const SubjectSkinHudState&) {
    return unavailable("setObserverSkinAndHud");
}

Status setFirstPersonHandsVisible(Context&, WorldGuard, bool) { return unavailable("setFirstPersonHandsVisible"); }

Status applyWorldEnvironment(Context& ctx, WorldGuard guard, const WorldEnvironmentState& state) {
    return onGameThread(ctx, "applyWorldEnvironment", guard, [&](auto& rt) -> Status {
        if (state.disableFog || state.hideParticles || (state.solidSky && !rt.isSolidSkyHooked())
            || !rt.isWorldEnvHooked())
            return unavailable("applyWorldEnvironment");
        const auto& anchors = rt.anchors();
        const bool  weather = state.rainLevel || state.lightningLevel || state.lockWeather;
        if (weather
            && (anchors.dimensionWeatherOff < 0 || anchors.weatherRainTargetOff < 0
                || anchors.weatherLightningTargetOff < 0 || anchors.clientLevelGetDimensionSlot < 0))
            return unavailable("applyWorldEnvironment", "Weather targets unavailable");
        const auto color = state.solidSkyColor.value_or(core::model::Vec3{0, 1, 0});
        if (!std::isfinite(color.x) || !std::isfinite(color.y) || !std::isfinite(color.z)
            || !std::isfinite(state.rainLevel.value_or(0)) || !std::isfinite(state.lightningLevel.value_or(0))
            || !std::isfinite(state.partialTickOverride.value_or(0)))
            return failure(ErrorCode::InvalidArgument, "applyWorldEnvironment", "Invalid environment value");
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        const auto channel = [](float c) {
            return static_cast<std::uint32_t>(std::clamp(c, 0.0f, 1.0f) * 255.0f + 0.5f);
        };
        visuals::setReplayWorldEnvActive(true);
        visuals::setReplaySolidSky(
            state.solidSky,
            (channel(color.x) << 16) | (channel(color.y) << 8) | channel(color.z)
        );
        visuals::setReplayWorldTimeOverride(state.timeOfDay);
        if (state.timeOfDay)
            visuals::setReplayWorldTimeState(
                *state.timeOfDay,
                !state.stopDaylightCycle,
                state.partialTickOverride.value_or(0)
            );
        const auto                   identity = rt.activeWorldIdentity();
        const ports::WorldWriteGuard write{guard.generation, guard.sessionId, identity.levelId, identity.worldName};
        if (weather)
            rt.pinWeatherAsync(state.rainLevel.value_or(0), state.lightningLevel.value_or(0), 0, false, {}, write);
        if (state.timeOfDay && anchors.hasWorldTimeHooks()) rt.applyWorldTimeAsync(*state.timeOfDay, {}, write);
        if (anchors.worldClockSetStoppedVa) rt.setDaylightCycleStoppedAsync(state.stopDaylightCycle, {}, write);
#endif
        return okStatus();
    });
}

Status restoreWorldEnvironment(Context& ctx, WorldGuard guard) {
    return onGameThread(ctx, "restoreWorldEnvironment", guard, [&](auto& rt) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        visuals::setReplayWorldEnvActive(false);
#endif
        const auto identity = rt.activeWorldIdentity();
        if (rt.anchors().worldClockSetStoppedVa)
            rt.setDaylightCycleStoppedAsync(
                false,
                {},
                {guard.generation, guard.sessionId, identity.levelId, identity.worldName}
            );
        return okStatus();
    });
}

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

Status setListener(Context&, const AudioListenerData&) { return unavailable("setListener"); }

Status playMemorySound(Context& ctx, const MemorySoundPlayRequest& request) {
    if (request.bytes.empty() || !std::isfinite(request.volume) || !std::isfinite(request.pitch))
        return failure(ErrorCode::InvalidArgument, "playMemorySound", "Invalid sound payload or gain");
    auto bindings = bindingsOf(ctx);
    try {
        if (!bindings || !bindings->playMemorySound || !bindings->hasMemoryAudio || !bindings->hasMemoryAudio())
            return unavailable("playMemorySound");
        if (bindings->playMemorySound(request)) return okStatus();
    } catch (...) {
        return failure(ErrorCode::Failed, "playMemorySound", "Sound callback threw");
    }
    return failure(ErrorCode::Failed, "playMemorySound", "Memory playback failed");
}

Status clearMemorySoundCache(Context& ctx) {
    auto bindings = bindingsOf(ctx);
    if (!bindings || !bindings->clearMemorySoundCache) return unavailable("clearMemorySoundCache");
    try {
        bindings->clearMemorySoundCache();
        return okStatus();
    } catch (...) {
        return failure(ErrorCode::Failed, "clearMemorySoundCache", "Cache release failed");
    }
}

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
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (!callbacks.hasMemoryAudio && !callbacks.playMemorySound && !callbacks.clearMemorySoundCache) {
        auto port                 = std::make_shared<AndroidGameRuntimePort>();
        callbacks.hasMemoryAudio  = [port] { return port->capabilities().memoryAudio; };
        callbacks.playMemorySound = [port](const game::MemorySoundPlayRequest& sound) {
            return port->playMemorySound(
                {sound.soundName,
                 sound.contentHash,
                 sound.bytes.data(),
                 sound.bytes.size(),
                 sound.is3D,
                 sound.minDistance,
                 sound.maxDistance,
                 sound.volume,
                 sound.pitch,
                 sound.useLegacyMaxDistance,
                 sound.isTTS}
            );
        };
        callbacks.clearMemorySoundCache = [port] { port->clearMemorySoundCache(); };
    }
#endif
    auto            bindings = std::make_shared<AndroidProviderCallbacks>(std::move(callbacks));
    std::lock_guard lock(ctx.mutex);
    bindings.swap(ctx.bindings);
}

void detachAndroidBindings(game::Context& ctx) {
    std::shared_ptr<AndroidProviderCallbacks> detached;
    std::lock_guard                           lock(ctx.mutex);
    detached.swap(ctx.bindings);
}

bool dispatchClientTick(game::Context& ctx, const game::TickSample& sample) {
    game::settleEvictions(ctx);
    return game::dispatch(ctx, &game::IngressCallbacks::onClientTick, sample);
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
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (session.guard != game::currentGuard(ctx)) return;
#endif
    {
        std::lock_guard lock(ctx.mutex);
        if (ctx.released || session.guard.generation != ctx.generation) return;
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
