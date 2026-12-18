#include "WindowsProviderBindings.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/RecordingSnapshotReadiness.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/game/Audio.h"
#include "playback/game/Client.h"
#include "playback/game/Render.h"
#include "playback/game/View.h"
#include "playback/game/World.h"
#include "playback/ports/PlatformHost.h"

#if defined(PLAYBACK_PLATFORM_WINDOWS) && __has_include("mc/world/level/Level.h")
#define PLAYBACK_NATIVE_REPLAY_CONTEXT
#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/resource/PackIdVersion.h"
#include "mc/deps/core/sem_ver/SemVersion.h"
#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/deps/ecs/strict/StrictEntityContext.h"
#include "mc/deps/vanilla_components/StateVectorComponent.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/MovementWasCorrectedComponent.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/network/packet/PackInfoData.h"
#include "mc/platform/UUID.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/dimension/Dimension.h"
#include "playback/platform/windows/game/compat/PackCompat.h"
#include "playback/platform/windows/replay/WindowsNativeWorldLaunch.h"
#include "playback/platform/windows/replay/WindowsReplayContext.h"
#include "playback/platform/windows/runtime/WindowsGameRuntime.h"
#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"
#include "playback/platform/windows/visuals/ReplayFirstPersonHandHooks.h"
#endif

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <fstream>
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
using Bindings       = platform::windows::mc::WindowsRecordingBindings;
using ReplayBindings = platform::windows::mc::WindowsReplayBindings;
using ReplayPtr      = std::shared_ptr<const ReplayBindings>;
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
auto* nativeContext(const ReplayBindings& b) {
    auto* runtime = dynamic_cast<platform::windows::WindowsGameRuntime*>(b.runtime);
    return runtime ? runtime->replayContext() : nullptr;
}
#endif
constexpr char             pendingReason[] = "Windows primitive has no registered implementation";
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

CapabilitySnapshot
measured(std::uint64_t revision, const Bindings* bindings = nullptr, const ReplayBindings* replay = nullptr) {
    auto state = [bindings, replay](const char* name) {
        return CapabilityState{false, version, name, bindings || replay ? pendingReason : "Windows bindings detached"};
    };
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
    s.packetReplay        = state("client.packetReplay");
    s.persistentBlocks    = state("world.persistentBlocks");
    s.persistentItems     = state("world.persistentItems");
    s.memoryAudio         = state("audio.memoryAudio");
    s.nativeSpatialAudio  = state("audio.nativeSpatialAudio");
    s.particleAging       = state("view.particleAging");
    auto const sources    = bindings ? bindings->recordingPorts : ports::NativeRecordingPorts{};
    auto*      world      = sources.worldSnapshot;
    auto const runtime =
        bindings && bindings->runtime ? bindings->runtime->capabilities() : ports::RuntimeCapabilities{};
    auto const caps = replay && replay->runtime ? replay->runtime->capabilities() : ports::RuntimeCapabilities{};
    auto const p    = replay && replay->runtime ? replay->replayPorts : ports::NativeReplayPorts{};
    auto       set  = [](CapabilityState& target, bool available, const char* reason) {
        target.available = available;
        target.reason    = available ? "" : reason;
    };
    set(s.clientTick, runtime.clientTick || caps.clientTick, "Client tick hook unavailable");
    set(s.packetCapture, runtime.packetCapture && sources.captureEvents, "Network hook or capture events unavailable");
    set(s.packetCodec, runtime.packetCodec || caps.packetCodec, "Packet codec unavailable");
    set(s.worldSnapshot, world != nullptr, "World snapshot source unavailable");
    set(s.persistentChunks,
        world && world->supportsPersistentCrossVersion(),
        "Snapshot source lacks persistent chunks");
    set(s.asyncExport, world && world->supportsAsyncExport(), "Snapshot source lacks asynchronous export");
    set(s.resourcePacks,
        replay ? caps.resourcePacks && p.worldLaunch && p.worldLaunch->areResourcePacksReady()
               : runtime.resourcePacks && sources.resourcePackSource,
        "Pack repository or source unavailable");
    set(s.packEmbedding, runtime.packEmbedding && sources.resourcePackSource, "Pack cache or source unavailable");
    set(s.worldLaunch,
        caps.worldLaunch && p.worldLaunch && p.worldLaunch->isWorldLaunchReady(),
        "Replay launcher unavailable");
    set(s.dimensionChange, caps.dimensionChange, "Dimension runtime unavailable");
    set(s.chunkInjection, p.chunkInjection && caps.packetReplay, "Chunk injection or packet replay unavailable");
    set(s.observerPose, p.observerCamera != nullptr, "Observer camera unavailable");
    set(s.cameraRoll, p.observerCamera && caps.cameraRoll, "Camera roll unavailable");
    set(s.hideParticles, p.observerCamera && caps.hideParticles, "Particle visibility unavailable");
    set(s.solidSky, p.observerCamera && caps.solidSky, "Solid sky unavailable");
    set(s.seekFreeze, caps.seekFreeze, "Seek freeze unavailable");
    set(s.subjectHidden, p.entityView && caps.subjectHiding, "Subject hiding unavailable");
    set(s.observerSkinHud, p.entityView != nullptr, "Entity view unavailable");
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
    auto*      native = replay ? nativeContext(*replay) : nullptr;
    const bool actors = p.entityView && native && native->replayLevel();
    set(s.entityInterpolation, actors, "Replay actor registry unavailable");
    set(s.firstPersonHands,
        actors && visuals::isReplayFirstPersonHandsInstalled() && visuals::isReplaySubjectFollowed(),
        "Hand rendering unavailable");
#endif
    set(s.screenPreview, caps.screenPreview, "Screen preview unavailable");
    set(s.blockRaycast, p.observerCamera && caps.blockRaycast, "Block picker unavailable");
    set(s.packetReplay, caps.packetReplay, "Replay packet handler unavailable");
    set(s.persistentBlocks, caps.persistentBlocks, "Replay dimension unavailable");
    set(s.persistentItems, caps.persistentItems, "Replay player unavailable");
    set(s.memoryAudio, caps.memoryAudio, "Memory sound playback unavailable");
    set(s.nativeSpatialAudio, caps.nativeSpatialAudio && caps.memoryAudio, "Native spatial playback unavailable");
    set(s.particleAging, caps.particleAging, "Particle engine unavailable");
    set(s.fmodCapture, false, "No capture worker bound");
    set(s.exportClock, false, "No export clock bound");
    return s;
}

bool finitePosition(core::model::Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool validCameraPose(const CameraPose& pose) {
    return pose.valid && finitePosition(pose.position) && std::isfinite(pose.yaw) && std::isfinite(pose.pitch)
        && std::isfinite(pose.roll) && pose.fov > 0 && pose.fov < 180;
}
} // namespace

struct Context {
    struct Lifetime {
        std::mutex mutex;
        Context*   context{};
    };
    std::shared_ptr<Lifetime>       lifetime = std::make_shared<Lifetime>();
    std::shared_ptr<const Bindings> bindings;
    ReplayPtr                       replayBindings;
    struct ReplayState {
        bool                                isolated{};
        bool                                preview{};
        std::optional<WorldGuard>           particleClock;
        AudioListenerData                   listener{};
        bool                                packFailure{};
        std::string                         mountedArchive;
        world::LaunchWorldStatus            launch;
        world::DimensionChangeStatus        dimension;
        std::shared_ptr<std::atomic<bool>>  cancellation;
        std::optional<std::int64_t>         subject;
        core::replay::EntityVisibilityState visibility;
        WorldGuard                          visibilityGuard{};
        std::optional<WorldGuard>           environment;
        std::optional<int>                  time;
        std::optional<std::array<float, 3>> weather;
        void                                cancel() {
            if (cancellation) cancellation->store(true);
            cancellation.reset();
            dimension = {};
        }
    } replay;
    bool captureActive{};
    bool capturePaused{};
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

    Context() {
        session.guard.generation = generation;
        lifetime->context        = this;
    }
    Ticket issue() { return {generation, ++sequence}; }
    bool   settled() const {
        return !tasks.pending && !pendingPicks && !captures.pending && !receipts.pending && !inFlight;
    }
};

namespace {
std::shared_ptr<const Bindings> bound(Context& c) {
    std::lock_guard lock(c.mutex);
    return c.released ? nullptr : c.bindings;
}

ReplayPtr replayBound(Context& c) {
    std::lock_guard lock(c.mutex);
    return c.released ? nullptr : c.replayBindings;
}

bool replayThread(const ReplayBindings& b) {
    return b.isOnGameThread ? b.isOnGameThread() : b.runtime && b.runtime->isOnGameThread();
}

Error rejected(const char* name, std::string reason = {}) {
    return makeError(
        ErrorCode::Rejected,
        version,
        name,
        reason.empty() ? "Native replay operation rejected" : std::move(reason)
    );
}

struct ReplayAccess {
    ReplayPtr             binding;
    Error                 error;
    explicit              operator bool() const { return binding != nullptr; }
    const ReplayBindings* operator->() const { return binding.get(); }
};

ReplayAccess accessReplay(Context& c, const char* name, std::optional<WorldGuard> guard = {}) {
    ReplayPtr b;
    {
        std::lock_guard lock(c.mutex);
        if (c.released) return {nullptr, unavailable(name)};
        if (guard && *guard != c.session.guard) return {nullptr, stale(name)};
        b = c.replayBindings;
    }
    if (!b || !b->runtime) return {nullptr, unavailable(name)};
    if (!replayThread(*b)) return {nullptr, wrongThread(name)};
    if (guard
        && (guard->sessionId != b->runtime->worldSessionId()
            || guard->dimensionId != b->runtime->dimensionRuntime().readDimensionTransitionSnapshot().localDimensionId))
        return {nullptr, stale(name)};
    std::lock_guard lock(c.mutex);
    if (c.released || b != c.replayBindings) return {nullptr, unavailable(name)};
    if (guard && *guard != c.session.guard) return {nullptr, stale(name)};
    return {std::move(b), {}};
}

ports::NativeRecordingPorts sources(Context& c) {
    auto b = bound(c);
    return b ? b->recordingPorts : ports::NativeRecordingPorts{};
}

bool onGameThread(Context& c, const std::shared_ptr<const Bindings>& b) {
    if (b && b->isOnGameThread) return b->isOnGameThread();
    if (b && b->runtime) return b->runtime->isOnGameThread();
    if (auto r = replayBound(c)) return replayThread(*r);
    return c.owner == std::this_thread::get_id();
}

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

template <class Member, class Value>
void deliver(Context& c, Member member, const Value& value) {
    std::unique_lock lock(c.mutex);
    auto             callbacks = c.ingress;
    if ((!c.bindings && !c.replayBindings) || c.released || !callbacks || !(callbacks.get()->*member)) return;
    Dispatch dispatch(c);
    lock.unlock();
    (callbacks.get()->*member)(value);
}

// A queued wake-up or thumbnail callback may arrive after a drain, restart or context destruction.
template <class Fn>
void withContext(const std::weak_ptr<Context::Lifetime>& weak, Ticket ticket, Fn fn) {
    auto lifetime = weak.lock();
    if (!lifetime) return;
    std::unique_lock gate(lifetime->mutex);
    if (!lifetime->context) return;
    auto&            c = *lifetime->context;
    std::unique_lock lock(c.mutex);
    if (c.released || c.generation != ticket.generation) return;
    Dispatch dispatch(c);
    lock.unlock();
    gate.unlock();
    fn(c);
}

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
    if (!context || !context->isolated || context->owner != std::this_thread::get_id()) return;
    auto lifetime = context->lifetime;
    {
        std::lock_guard gate(lifetime->mutex);
        if (!system::isSettled(*context)) return;
        lifetime->context = nullptr;
    }
    delete context;
}

namespace system {
Result<StoragePaths> storagePaths(Context& c) {
    auto& host = ports::platformHost();
    auto  root = host.dataDir();
    if (root.empty()) return unavailable("system.storagePaths");
    auto utf8 = [](const std::filesystem::path& path) {
        auto bytes = path.u8string();
        return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    auto worlds = [](auto& platform, const ReplayPtr& b) -> std::filesystem::path {
        if constexpr (requires { platform.worldsDir(); }) return platform.worldsDir();
        else return b && b->runtime ? b->runtime->worldsRootPath() : std::filesystem::path{};
    };
    return StoragePaths{
        utf8(root),
        utf8(root / "replays"),
        utf8(root / "cache"),
        utf8(host.configDir()),
        utf8(worlds(host, replayBound(c)))
    };
}
std::int64_t steadyNowNs(Context&) {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
std::int64_t wallNowMs(Context&) {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}
void log(Context&, LogLevel level, std::string_view message) {
    ports::platformHost().log(static_cast<ports::LogLevel>(level), message);
}
std::string  gameVersion(Context&) { return version; }
std::int32_t protocolVersion(Context& c) {
    auto b = bound(c);
    return b && b->protocolVersion ? b->protocolVersion() : ports::platformHost().currentProtocolVersion();
}
std::string                            platformName(Context&) { return "windows"; }
std::string                            activeLocale(Context&) { return "en_US"; }
bool                                   isTouchPrimary(Context&) { return false; }
Result<std::vector<ResourcePackEntry>> activeResourcePacks(Context& c) {
    constexpr auto name = "system.activeResourcePacks";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
    if (auto* launch = dynamic_cast<platform::windows::replay::WindowsNativeWorldLaunch*>(b->replayPorts.worldLaunch)) {
        std::vector<ResourcePackEntry> result;
        std::string                    path;
        {
            std::lock_guard lock(c.mutex);
            path = c.replay.mountedArchive;
        }
        if (auto info = launch->getReplayResourcePacksInfo()) {
            for (const auto& pack : compat::resourcePacksOf(*info)) {
                const auto& id = *pack.mPackIdVersion;
                result.push_back(
                    {id.mId->asString(), id.mVersion->asString(), path, static_cast<std::uint32_t>(result.size())}
                );
            }
        }
        return result;
    }
#endif
    return unavailable(name);
}
namespace {
std::filesystem::path stagingPath(std::string_view path);
Status prepareArchive(Context& c, const ReplayAccess& b, std::string_view path, bool mount, bool prepare) {
    constexpr auto name   = "system.mountReplayArchivePacks";
    auto*          launch = b->replayPorts.worldLaunch;
    auto*          zip    = ports::tryZipArchive();
    if (!launch || !zip) return unavailable(name);
    const auto                          file = stagingPath(path);
    core::format::PlaybackArchiveReader archive;
    core::format::ReplaySnapshotBatch   snapshot;
    std::string                         reason;
    if (!archive.open(*zip, file, &reason) || !archive.loadChunkSnapshot(0, snapshot, &reason))
        return rejected(name, std::move(reason));
    std::vector<core::format::SerializedPacket> packets;
    for (auto& packet : snapshot.packets)
        if (packet.isConfiguration) packets.push_back({packet.packetId, std::move(packet.payload)});
    bool ok =
        mount ? launch->mountReplayResourcePacks(file, packets, &reason) : launch->disableReplayResourcePacks(&reason);
    if (ok && prepare) {
        ok = launch->prepareStartGame(packets, &reason) && launch->prepareRecordedBlockRegistry(packets, &reason)
          && launch->prepareRecordedItemRegistry(packets, &reason);
        if (ok) launch->prepareCustomDimensions(packets, archive.snapshotContexts());
    }
    {
        std::lock_guard lock(c.mutex);
        if (b.binding == c.replayBindings) {
            c.replay.packFailure    = !ok;
            c.replay.mountedArchive = ok && mount ? std::string(path) : std::string{};
        }
    }
    (void)client::refreshCapabilities(c, RefreshReason::ResourcePackMount);
    if (!ok) return rejected(name, std::move(reason));
    return okStatus();
}
} // namespace
Status mountReplayArchivePacks(Context& c, std::string_view path) {
    constexpr auto name = "system.mountReplayArchivePacks";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    if (path.empty()) return invalid(name);
    return prepareArchive(c, b, path, true, false);
}
ReplayResourcePackStatusData replayResourcePackStatus(Context& c) {
    auto                         b = accessReplay(c, "system.replayResourcePackStatus");
    ReplayResourcePackStatusData result;
    if (!b || !b->replayPorts.worldLaunch) {
        result.error = b ? "Replay pack port unavailable" : b.error.reason;
        return result;
    }
    using State           = ports::ServerResourcePackStatus;
    auto state            = b->replayPorts.worldLaunch->replayResourcePackStatus();
    result.loaded         = state == State::Loaded;
    result.disabledByUser = state == State::Skipped;
    result.hasServerPacks = result.loaded || result.disabledByUser || state == State::Failed;
    if (result.loaded) {
        auto entries = activeResourcePacks(c);
        if (isOk(entries)) result.mountedCount = static_cast<std::uint32_t>(std::get<0>(entries).size());
    }
    if (state == State::Failed) result.error = "Replay resource pack mount failed";
    if (state == State::Unavailable) result.error = "Replay resource packs unavailable";
    return result;
}
Result<ResourcePackMountReport> mountResourcePacks(Context& c, const std::vector<ResourcePackEntry>& packs) {
    constexpr auto name = "system.mountResourcePacks";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    if (!b->replayPorts.worldLaunch) return unavailable(name);
    for (const auto& pack : packs)
        if (pack.uuid.empty() || pack.version.empty() || pack.path.empty()) return invalid("system.resourcePacks");
    // The native launcher replaces its entire stack on each mount. Never discard an earlier entry.
    ResourcePackMountReport report;
    if (packs.empty()) {
        auto result = unmountResourcePacks(c);
        if (auto* error = errorOf(result)) return *error;
    } else if (std::ranges::all_of(packs, [&](const auto& entry) { return entry.path == packs.front().path; })) {
        auto result = mountReplayArchivePacks(c, packs.front().path);
        auto status = replayResourcePackStatus(c);
        auto active = activeResourcePacks(c);
        for (const auto& entry : packs) {
            if (auto* error = errorOf(result)) report.failures.push_back(*error);
            else if (!status.loaded || !isOk(active)
                     || !std::ranges::any_of(std::get<0>(active), [&](const ResourcePackEntry& mounted) {
                            return mounted.uuid == entry.uuid && mounted.version == entry.version;
                        }))
                report.failures.push_back(rejected(name, entry.uuid + ": pack not loaded"));
            else report.mountedIds.push_back(entry.uuid);
        }
    } else {
        for (const auto& entry : packs)
            report.failures.push_back(
                makeError(ErrorCode::Unavailable, version, name, entry.uuid + ": a single replay archive is required")
            );
    }
    report.allMounted = report.failures.empty();
    std::lock_guard lock(c.mutex);
    if (b.binding == c.replayBindings) c.replay.packFailure = !report.allMounted;
    return report;
}
Status unmountResourcePacks(Context& c) {
    constexpr auto name = "system.unmountResourcePacks";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    if (!b->replayPorts.worldLaunch) return unavailable(name);
    std::string reason;
    bool        ok = b->replayPorts.worldLaunch->disableReplayResourcePacks(&reason);
    {
        std::lock_guard lock(c.mutex);
        if (b.binding == c.replayBindings) {
            c.replay.packFailure = !ok;
            if (ok) c.replay.mountedArchive.clear();
        }
    }
    (void)client::refreshCapabilities(c, RefreshReason::ResourcePackMount);
    if (!ok) return rejected(name, std::move(reason));
    return okStatus();
}

namespace {
std::filesystem::path stagingPath(std::string_view path) {
    return std::filesystem::path(std::u8string(path.begin(), path.end()));
}
class ArchiveWriter final : public ports::IArchiveEntryWriter {
    const PackExportOutput::EntryWriter& write;

public:
    explicit ArchiveWriter(const PackExportOutput::EntryWriter& writer) : write(writer) {}
    bool writeBuffer(std::string_view name, std::span<const std::uint8_t> bytes, ports::ArchiveCompression) override {
        return write && write(name, bytes.data(), bytes.size());
    }
    bool writeFile(
        std::string_view             name,
        const std::filesystem::path& file,
        ports::ArchiveCompression    compression
    ) override {
        std::ifstream        stream(file, std::ios::binary | std::ios::ate);
        const std::streamoff length = stream.tellg();
        if (length < 0 || !stream.seekg(0)) return false;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
        if (length && !stream.read(reinterpret_cast<char*>(bytes.data()), length)) return false;
        return writeBuffer(name, bytes, compression);
    }
};
} // namespace

Status beginRecordingPackCapture(Context& c, std::string_view stagingDir) {
    if (stagingDir.empty()) return invalid("system.beginRecordingPackCapture");
    auto* packs = sources(c).resourcePackSource;
    if (!packs) return unavailable("system.beginRecordingPackCapture");
    packs->onRecordingStarted(stagingPath(stagingDir));
    return okStatus();
}
Status observeRecordingPackConfigPackets(
    Context&                                                                c,
    const std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>>& packets
) {
    auto* packs = sources(c).resourcePackSource;
    if (!packs) return unavailable("system.observeRecordingPackConfigPackets");
    std::vector<core::format::SerializedPacket> converted;
    converted.reserve(packets.size());
    for (auto const& [id, bytes] : packets) converted.push_back({id, std::string(bytes.begin(), bytes.end())});
    packs->onSnapshotConfigurationPackets(converted);
    return okStatus();
}
Status cancelRecordingPackCapture(Context& c, bool aborted) {
    auto* packs = sources(c).resourcePackSource;
    if (!packs) return unavailable("system.cancelRecordingPackCapture");
    if (aborted) packs->onRecordingAborted();
    else packs->onPendingRecordingDiscarded();
    return okStatus();
}
Result<PackExportOutput> takeRecordingPackExport(Context& c) {
    auto* packs = sources(c).resourcePackSource;
    if (!packs) return unavailable("system.takeRecordingPackExport");
    auto             job = packs->takePackExportJob();
    PackExportOutput output;
    if (job.finalizeStagedPacks)
        output.finalizeStagedPacks = [finish = std::move(job.finalizeStagedPacks)](std::string_view path) {
            finish(stagingPath(path));
        };
    if (job.writeResourcePacks)
        output.writeResourcePacks = [run = std::move(job.writeResourcePacks)](
                                        std::string_view                     path,
                                        const PackExportOutput::EntryWriter& writer,
                                        std::size_t&                         count,
                                        std::size_t&                         entries,
                                        std::uint64_t&                       bytes
                                    ) {
            ArchiveWriter adapter(writer);
            auto          stats = run(adapter, stagingPath(path));
            count               = stats.packs;
            entries             = stats.entries;
            bytes               = stats.bytes;
        };
    return output;
}

Result<Ticket> postToGameThread(
    Context&                         c,
    WorldGuard                       guard,
    std::function<void()>            task,
    std::function<void(TaskOutcome)> completion
) {
    constexpr auto name = "system.postToGameThread";
    if (!task || !completion) return invalid(name);
    auto       b          = bound(c);
    auto       r          = replayBound(c);
    const bool gameThread = onGameThread(c, b);
    if (gameThread) (void)client::sessionState(c);
    std::list<Context::Task> evicted;
    std::unique_lock         lock(c.mutex);
    auto&                    queue = c.tasks;
    if (guard != c.session.guard) return stale(name);
    if (queue.closed || c.released) return closed(name);
    if (b != c.bindings || r != c.replayBindings || (!b && !r)) return unavailable(name);
    const bool useReplay = r
                        && (!b || c.replay.isolated || c.replay.launch.outcome == world::LaunchWorldOutcome::Pending
                            || c.replay.launch.outcome == world::LaunchWorldOutcome::Ready);
    const auto& enqueue   = useReplay ? r->enqueueGameThread : b->enqueueGameThread;
    auto*       scheduler = useReplay ? r->runtime : b->runtime;
    if (!enqueue && !scheduler && !gameThread) return unavailable(name);
    // A producer cannot deliver a game-thread eviction from another thread.
    if (queue.items.size() >= queueLimit && !gameThread) return busy(name);
    const Ticket ticket = c.issue();
    queue.items.emplace_back(ticket, guard, std::move(task), std::move(completion));
    ++queue.pending;
    if (queue.items.size() > queueLimit) {
        evicted.splice(evicted.end(), queue.items, queue.items.begin());
        Dispatch dispatch(c, &queue.pending);
        lock.unlock();
        evicted.front().complete(TaskOutcome::Evicted);
        evicted.clear();
    } else lock.unlock();
    auto wake = [weak = std::weak_ptr(c.lifetime), ticket] {
        withContext(weak, ticket, [](Context& target) { platform::windows::mc::pumpPendingGameTasks(target); });
    };
    try {
        if (enqueue) enqueue(std::move(wake));
        else if (scheduler) scheduler->enqueueGameThread(std::move(wake));
        else wake();
    } catch (...) {
        lock.lock();
        auto it = std::ranges::find_if(queue.items, [ticket](const Context::Task& item) {
            return item.ticket.generation == ticket.generation && item.ticket.sequence == ticket.sequence;
        });
        if (it == queue.items.end()) return ticket;
        evicted.splice(evicted.end(), queue.items, it);
        --queue.pending;
        lock.unlock();
        return makeError(ErrorCode::Rejected, version, name, "Game thread scheduling failed");
    }
    return ticket;
}
std::size_t pendingTaskCount(Context& c) {
    std::lock_guard lock(c.mutex);
    return c.tasks.pending;
}
Status drainTasks(Context& c) {
    if (!onGameThread(c, bound(c)) || Dispatch::inside(c)) return wrongThread("system.drainTasks");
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
    c.generation               = nextGeneration.fetch_add(1, std::memory_order_relaxed);
    c.session.guard.generation = c.generation;
    c.sequence                 = 0;
    c.tasks.closed = c.captures.closed = c.receipts.closed = false;
    c.renderReleased = c.released = false;
    lock.unlock();
    return refreshCapabilities(c, RefreshReason::Startup);
}
CapabilitySnapshot capabilitySnapshot(Context& c) {
    std::lock_guard lock(c.mutex);
    return c.capabilities;
}
Status refreshCapabilities(Context& c, RefreshReason reason) {
    if (reason > RefreshReason::Manual) return invalid("client.refreshCapabilities");
    std::unique_lock lock(c.mutex);
    if (c.released) return closed("client.refreshCapabilities");
    auto b = c.bindings;
    auto r = c.replayBindings;
    lock.unlock();
    auto snapshot = measured(0, b.get(), r.get());
    lock.lock();
    if (c.released || c.bindings != b || c.replayBindings != r) return closed("client.refreshCapabilities");
    snapshot.revision = c.capabilities.revision + 1;
    c.capabilities    = snapshot;
    if (c.ingress && c.ingress->onCapabilitiesChanged) {
        Dispatch dispatch(c);
        auto     callbacks = c.ingress;
        lock.unlock();
        callbacks->onCapabilitiesChanged(snapshot);
    }
    return okStatus();
}
SessionState sessionState(Context& c) {
    auto                          b         = bound(c);
    auto                          r         = replayBound(c);
    bool                          useReplay = false;
    ports::NativeWorldLaunchState launch{};
    if (r && r->runtime && replayThread(*r)) {
        if (r->replayPorts.worldLaunch) launch = r->replayPorts.worldLaunch->observeWorldLaunchState();
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
        if (auto* native = nativeContext(*r)) useReplay = native->sessionActive.load(std::memory_order_acquire);
#endif
        std::lock_guard lock(c.mutex);
        useReplay = useReplay || !b || !b->runtime || launch.joined || launch.cleanupPending || c.replay.isolated
                 || c.replay.launch.outcome == world::LaunchWorldOutcome::Pending
                 || c.replay.launch.outcome == world::LaunchWorldOutcome::Ready;
    }
    if (!useReplay && (!b || !b->runtime || !onGameThread(c, b))) {
        std::lock_guard lock(c.mutex);
        return c.session;
    }
    auto&        runtime = useReplay ? *r->runtime : *b->runtime;
    SessionState state;
    state.guard.sessionId        = runtime.worldSessionId();
    state.inWorld                = runtime.isInWorld();
    state.inServer               = runtime.isInServer();
    auto dim                     = runtime.dimensionRuntime().readDimensionTransitionSnapshot();
    state.loadingScreenVisible   = dim.loadingScreenVisible;
    state.waitingForDimensionAck = dim.waitingForAck;
    state.playerAvailable        = dim.playerAvailable;
    state.clientAvailable        = dim.clientAvailable;
    state.readyToRender          = dim.readyToRender;
    state.hasDimensionHeightRange =
        dim.dimensionMinHeight && dim.dimensionMaxHeight && *dim.dimensionMinHeight < *dim.dimensionMaxHeight;
    state.worldReady = core::recording::evaluateSnapshotReadiness(state.inWorld, dim, false).status
                    == ports::RecordingSnapshotStatus::Ready;
    state.networkReady      = useReplay && r->replayPorts.worldLaunch ? launch.networkReady
                            : !useReplay && b->networkReady
                                ? b->networkReady()
                                : dim.clientAvailable && (state.inServer || state.inWorld) && !dim.waitingForAck;
    state.guard.dimensionId = state.dimensionId = dim.localDimensionId;
    auto info                    = core::recording::resolveRecordingDimensionInfo(state.dimensionId, &dim);
    state.dimensionMinHeight     = dim.dimensionMinHeight.value_or(info.minHeight);
    state.dimensionMaxHeight     = dim.dimensionMaxHeight.value_or(info.maxHeight);
    state.dimensionName          = dim.dimensionName.empty() ? info.name : dim.dimensionName;
    state.degradedDimensionRange = info.degradedDimensionRange;
    auto worldInfo               = runtime.activeWorldIdentity();
    state.worldName              = std::move(worldInfo.worldName);
    state.levelId                = std::move(worldInfo.levelId);
    state.leaveDone              = runtime.isLeaveWorldDone();
    if (!useReplay && state.worldName.empty() && b->recordingPorts.worldSnapshot)
        state.worldName = b->recordingPorts.worldSnapshot->currentWorldName();
    auto identity              = runtime.readLocalIdentity();
    state.localIdentityTrusted = identity.isValid() && identity.worldSessionId == state.guard.sessionId;
    if (identity.worldSessionId == state.guard.sessionId) {
        state.localActorId   = identity.uniqueId.value_or(0);
        state.localRuntimeId = identity.runtimeId.value_or(0);
        if (identity.uuid) state.localPlayerUuid = std::bit_cast<UuidBytes>(*identity.uuid);
    }
    std::lock_guard lock(c.mutex);
    if (b == c.bindings && r == c.replayBindings && !c.released) {
        state.guard.generation = c.generation;
        if (state.guard == c.session.guard) state.gameType = c.session.gameType;
        c.session = std::move(state);
    }
    return c.session;
}
Status setPacketCaptureEnabled(Context& c, bool enabled) {
    auto b = bound(c);
    if (!b || !b->runtime) return unavailable("client.setPacketCaptureEnabled");
    b->runtime->setPacketCaptureEnabled(enabled);
    c.captureActive = enabled;
    if (!enabled) c.capturePaused = false;
    if (auto* events = b->recordingPorts.captureEvents) events->setCaptureActive(enabled, c.capturePaused);
    return okStatus();
}
Status setCapturePaused(Context& c, bool paused) {
    auto* events = sources(c).captureEvents;
    if (!events) return unavailable("client.setCapturePaused");
    c.capturePaused = paused;
    events->setCaptureActive(c.captureActive, paused);
    return okStatus();
}
Status setReplayIsolation(Context& c, bool enabled) {
    auto b = accessReplay(c, "client.setReplayIsolation");
    if (!b) return b.error;
    const bool joined = enabled && b->runtime->isInWorld();
    return setReplayIsolationState(c, {enabled, joined, joined});
}
Status setReplayIsolationState(Context& c, const ReplayIsolationState& state) {
    auto b = accessReplay(c, "client.setReplayIsolationState");
    if (!b) return b.error;
    b->runtime->setReplayIsolation(state.active, state.joined, state.suppressServerSubTick);
    std::lock_guard lock(c.mutex);
    if (b.binding == c.replayBindings) c.replay.isolated = state.active;
    return okStatus();
}
Status setSimulationPaused(Context& c, bool paused) {
    auto b = accessReplay(c, "client.setSimulationPaused");
    if (!b) return b.error;
    b->runtime->setSimulationPaused(paused);
    return okStatus();
}
Status setSimulationTimeScale(Context& c, float scale) {
    constexpr auto name = "client.setSimulationTimeScale";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    if (!std::isfinite(scale) || scale < 0) return invalid(name);
    b->runtime->setSimulationTimeScale(scale);
    if (b->replayPorts.observerCamera) b->replayPorts.observerCamera->onPlaybackSpeedChanged(scale);
    return okStatus();
}
Status setLevelSimPaused(Context& c, bool paused) {
    auto b = accessReplay(c, "client.setLevelSimPaused");
    if (!b) return b.error;
    b->runtime->setLevelSimPaused(paused);
    return okStatus();
}
Status setExportTimelineActive(Context& c, bool active) {
    auto b = accessReplay(c, "client.setExportTimelineActive");
    if (!b) return b.error;
    b->runtime->setExportTimelineActive(active);
    return okStatus();
}
Result<SubChunkRequestBatch> takeSubChunkRequests(Context& c) {
    auto b = accessReplay(c, "client.takeSubChunkRequests");
    if (!b) return b.error;
    return SubChunkRequestBatch{b->runtime->subChunkRequestCount(), b->runtime->takePendingSubChunkRequests()};
}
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
Status sendPacketToClient(Context& c, WorldGuard guard, std::uint32_t id, const std::uint8_t* data, std::size_t size) {
    constexpr auto name = "client.sendPacketToClient";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (id > UINT16_MAX || !data || !size) return invalid(name);
    if (!b->runtime->capabilities().packetReplay) return unavailable(name);
    auto bytes = std::string_view(reinterpret_cast<const char*>(data), size);
    if (!b->runtime->injectPacketOnGameThread(static_cast<std::uint16_t>(id), bytes)) return rejected(name);
    return okStatus();
}
Status releaseResources(Context& c) {
    if (!onGameThread(c, bound(c))) return wrongThread("client.releaseResources");
    std::lock_guard lock(c.mutex);
    if (!c.settled() || c.ingress || !c.overlays.empty() || c.savedGain || c.exportClock)
        return busy("client.releaseResources");
    c.released = true;
    c.replay.cancel();
    c.replay       = {};
    c.tasks.closed = c.captures.closed = c.receipts.closed = true;
    c.picks.clear();
    c.ownedPointers.clear();
    c.session       = {};
    c.captureActive = c.capturePaused = false;
    c.capabilities                    = measured(c.capabilities.revision + 1);
    return okStatus();
}
} // namespace client

namespace {
using NativeUuid = std::array<std::uint8_t, 16>;
ports::RecordingSessionIdentity nativeSession(const RecordingSessionInfo& s) {
    return {s.sessionId, std::bit_cast<NativeUuid>(s.localPlayerTargetUuid)};
}
ports::LocalPlayerRemapSpec nativeRemap(const LocalPlayerRemapData& r) {
    ports::LocalPlayerRemapSpec out{
        r.sourceUniqueId,
        r.sourceRuntimeId,
        {},
        r.targetUniqueId,
        r.targetRuntimeId,
        std::bit_cast<NativeUuid>(r.targetUuid)
    };
    if (r.sourceUuid) out.sourceUuid = std::bit_cast<NativeUuid>(*r.sourceUuid);
    return out;
}
template <class To, class From>
To convertPose(const From& p) {
    return {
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
}
template <class To>
To convertCamera(const ports::RecordingCameraSample& s) {
    return {s.offsetX, s.offsetY, s.offsetZ, s.fov, s.hasView, s.viewX, s.viewY, s.viewZ, s.viewYaw, s.viewPitch};
}
using NativePackets = std::vector<core::format::SerializedPacket>;
using Packets       = std::vector<SerializedPacketData>;
Packets gamePackets(NativePackets packets) {
    Packets out;
    out.reserve(packets.size());
    for (auto& p : packets) out.push_back({p.packetId, std::move(p.payload), {}});
    return out;
}
bool nativePackets(const Packets& packets, NativePackets& out) {
    out.reserve(packets.size());
    for (auto& p : packets) {
        // The snapshot codec stores only id and bytes; do not silently strip a wire mode.
        if (p.serializationMode) return false;
        out.push_back({p.packetId, p.payload});
    }
    return true;
}
template <class To, class From>
To snapshotContext(const From& s) {
    return {
        s.dimensionId,
        s.dimensionMinHeight,
        s.dimensionMaxHeight,
        s.x,
        s.y,
        s.z,
        s.yaw,
        s.pitch,
        s.cameraOffsetX,
        s.cameraOffsetY,
        s.cameraOffsetZ,
        s.fov,
        s.hasView,
        s.viewX,
        s.viewY,
        s.viewZ,
        s.viewYaw,
        s.viewPitch,
        s.dimensionName,
        s.degradedDimensionRange
    };
}
RecordingTickDeltaData gameDelta(ports::RecordingTickDelta d) {
    RecordingTickDeltaData out;
    out.failure = std::move(d.failure);
    out.packets = gamePackets(std::move(d.packets));
    out.entityMoves.reserve(d.entityMoves.size());
    for (auto& e : d.entityMoves)
        out.entityMoves.push_back(
            {e.actorUniqueId, e.x, e.y, e.z, e.pitch, e.yaw, e.headYaw, e.bodyYaw, e.onGround, e.isPlayer}
        );
    if (d.cameraSample) out.cameraSample = convertCamera<RecordingTickDeltaData::CameraSample>(*d.cameraSample);
    out.persistentChunks         = std::move(d.persistentChunks);
    out.persistentBlockDimension = d.persistentBlockDimension;
    out.persistentBlockUpdates.reserve(d.persistentBlockUpdates.size());
    for (auto& e : d.persistentBlockUpdates)
        out.persistentBlockUpdates.push_back({e.x, e.y, e.z, e.layer, std::move(e.blockNbt)});
    out.persistentItemUpdates.reserve(d.persistentItemUpdates.size());
    for (auto& e : d.persistentItemUpdates)
        out.persistentItemUpdates.push_back(
            {e.actorUniqueId,
             e.actorRuntimeId,
             static_cast<PersistentItemSlotKind>(e.slot),
             e.wasNonEmpty,
             std::move(e.itemNbt)}
        );
    return out;
}
ports::NativeRecordingPorts liveSources(Context& c, WorldGuard guard) {
    if (!onGameThread(c, bound(c))) return {};
    if (client::sessionState(c).guard != guard) return {};
    return sources(c);
}
Result<ports::NativeSnapshotRequest>
nativeRequest(const WorldSnapshotStepRequest& r, WorldGuard guard, const char* name) {
    if (r.dimensionId != guard.dimensionId) return invalid(name);
    ports::NativeSnapshotRequest out{
        r.finishNow,
        r.pendingDimensionSnapshot,
        r.dimensionId,
        nativeSession(r.session),
        nativeRemap(r.remapSpec),
        {}
    };
    if (!nativePackets(r.configurationPackets, out.configurationPackets)) return invalid(name);
    return out;
}
Result<WorldSnapshotStepResult>
stepSnapshot(Context& c, WorldGuard guard, const WorldSnapshotStepRequest& request, bool rotation, bool finalPass) {
    const char* name   = rotation ? "world.stepRotationWorldSnapshot" : "world.stepInitialWorldSnapshot";
    auto*       source = liveSources(c, guard).worldSnapshot;
    if (!source) return unavailable(name);
    auto input = nativeRequest(request, guard, name);
    if (auto* error = errorOf(input)) return *error;
    ports::RecordingSnapshotBundle bundle;
    WorldSnapshotStepResult        out;
    auto status = rotation ? source->stepRotationSnapshot(std::get<0>(input), bundle, finalPass, &out.error)
                           : source->stepInitialSnapshot(std::get<0>(input), bundle, &out.error);
    out.status  = static_cast<WorldSnapshotStatus>(status);
    out.context = snapshotContext<SnapshotContextData>(bundle.context);
    out.configurationPackets   = gamePackets(std::move(bundle.configurationPackets));
    out.levelChunkPackets      = gamePackets(std::move(bundle.levelChunkPackets));
    out.subChunkPackets        = gamePackets(std::move(bundle.subChunkPackets));
    out.persistentChunks       = std::move(bundle.persistentChunks);
    out.entityPackets          = gamePackets(std::move(bundle.entityPackets));
    out.localPlayerPayload     = std::move(bundle.localPlayerPayload);
    out.dimensionId            = bundle.dimensionId;
    out.degradedDimensionRange = bundle.degradedDimensionRange;
    if (bundle.sampledPose) out.sampledPose = convertPose<ActorPoseSample>(*bundle.sampledPose);
    return out;
}
} // namespace

namespace world {
Status beginRecordingSession(Context& c, const RecordingSessionInfo& session) {
    if (!session.sessionId) return invalid("world.beginRecordingSession");
    auto native = sources(c);
    if (!native.worldSnapshot || !native.entitySampler) return unavailable("world.beginRecordingSession");
    auto identity = nativeSession(session);
    native.worldSnapshot->onRecordingStarted(identity);
    native.entitySampler->onRecordingStarted(identity);
    if (native.viewSampler) native.viewSampler->resetCameraSampleCache();
    if (native.terrainCapture) native.terrainCapture->clear();
    c.captureActive = true;
    c.capturePaused = false;
    if (native.captureEvents) native.captureEvents->setCaptureActive(true, false);
    return okStatus();
}
Status endRecordingSession(Context& c, RecordingStopKind kind) {
    if (kind > RecordingStopKind::Discarded) return invalid("world.endRecordingSession");
    auto native = sources(c);
    if (!native.worldSnapshot || !native.entitySampler) return unavailable("world.endRecordingSession");
    c.captureActive = c.capturePaused = false;
    if (native.captureEvents) native.captureEvents->setCaptureActive(false, false);
    if (kind == RecordingStopKind::Stopped) native.worldSnapshot->onRecordingStopped();
    else {
        native.worldSnapshot->onRecordingAborted();
        if (native.snapshotState) native.snapshotState->invalidateSnapshotCache();
    }
    native.entitySampler->onRecordingStopped();
    if (native.terrainCapture) native.terrainCapture->clear();
    return okStatus();
}
Result<std::optional<SerializedPacketData>> synthesizeItemRegistryPacket(Context& c, WorldGuard guard) {
    auto* source = liveSources(c, guard).worldSnapshot;
    if (!source) return unavailable("world.synthesizeItemRegistryPacket");
    auto                                packet = source->synthesizeItemRegistryPacket();
    std::optional<SerializedPacketData> out;
    if (packet) out.emplace(packet->packetId, std::move(packet->payload), std::nullopt);
    return out;
}
Result<WorldSnapshotStepResult>
stepInitialWorldSnapshot(Context& c, WorldGuard guard, const WorldSnapshotStepRequest& request) {
    return stepSnapshot(c, guard, request, false, false);
}
Status beginRotationWorldSnapshot(Context& c, WorldGuard guard, const WorldSnapshotStepRequest& request) {
    constexpr auto name   = "world.beginRotationWorldSnapshot";
    auto*          source = liveSources(c, guard).worldSnapshot;
    if (!source) return unavailable(name);
    auto input = nativeRequest(request, guard, name);
    if (auto* error = errorOf(input)) return *error;
    std::string reason;
    if (!source->beginRotationSnapshot(std::get<0>(input), &reason))
        return makeError(ErrorCode::Failed, version, name, reason.empty() ? "Rotation snapshot rejected" : reason);
    return okStatus();
}
Result<WorldSnapshotStepResult>
stepRotationWorldSnapshot(Context& c, WorldGuard guard, const WorldSnapshotStepRequest& request, bool finalPass) {
    return stepSnapshot(c, guard, request, true, finalPass);
}
Status discardRotationWorldSnapshot(Context& c) {
    auto* source = sources(c).worldSnapshot;
    if (!source) return unavailable("world.discardRotationWorldSnapshot");
    source->discardRotationSnapshot();
    return okStatus();
}
Status notifySnapshotCommitted(Context& c, const WorldSnapshotStepResult& s) {
    auto* source = sources(c).entitySampler;
    if (!source) return unavailable("world.notifySnapshotCommitted");
    ports::RecordingSnapshotBundle bundle;
    bundle.context = snapshotContext<core::format::PlaybackSnapshotContext>(s.context);
    if (!nativePackets(s.configurationPackets, bundle.configurationPackets)
        || !nativePackets(s.levelChunkPackets, bundle.levelChunkPackets)
        || !nativePackets(s.subChunkPackets, bundle.subChunkPackets)
        || !nativePackets(s.entityPackets, bundle.entityPackets))
        return invalid("world.notifySnapshotCommitted");
    bundle.persistentChunks       = s.persistentChunks;
    bundle.localPlayerPayload     = s.localPlayerPayload;
    bundle.dimensionId            = s.dimensionId;
    bundle.degradedDimensionRange = s.degradedDimensionRange;
    if (s.sampledPose) bundle.sampledPose = convertPose<ports::LivePose>(*s.sampledPose);
    source->onChunkSnapshotCommitted(bundle);
    return okStatus();
}
Status releaseSnapshotWorkers(Context& c) {
    auto* source = sources(c).worldSnapshot;
    if (!source) return unavailable("world.releaseSnapshotWorkers");
    source->releaseWorkerPool();
    return okStatus();
}
Status markSnapshotColumnsDirty(Context& c, std::uint16_t id, std::string_view payload) {
    auto* source = sources(c).snapshotState;
    if (!source) return unavailable("world.markSnapshotColumnsDirty");
    source->markColumnsDirtyFromPacket(id, payload);
    return okStatus();
}
Status invalidateSnapshotCache(Context& c) {
    auto* source = sources(c).snapshotState;
    if (!source) return unavailable("world.invalidateSnapshotCache");
    source->invalidateSnapshotCache();
    return okStatus();
}
Status notifyWorldSessionChanged(Context& c, std::uint64_t id) {
    auto* source = sources(c).snapshotState;
    if (!source) return unavailable("world.notifyWorldSessionChanged");
    source->onWorldSessionChanged(id);
    return okStatus();
}
Status notifyDimensionChanged(Context& c, std::int32_t from, std::int32_t to) {
    auto* source = sources(c).snapshotState;
    if (!source) return unavailable("world.notifyDimensionChanged");
    source->onDimensionChanged(from, to);
    return okStatus();
}
Result<TerrainCaptureOutput>
handleTerrainCapturePacket(Context& c, std::uint16_t id, std::string_view payload, std::optional<std::int32_t> staged) {
    auto* source = sources(c).terrainCapture;
    if (!source) return unavailable("world.handleTerrainCapturePacket");
    auto result = source->handleBlobDependentTerrainPacket(id, payload, staged);
    return TerrainCaptureOutput{
        static_cast<TerrainCaptureDisposition>(result.disposition),
        gamePackets(std::move(result.packets)),
        std::move(result.persistentChunks)
    };
}
Result<TerrainCaptureOutput> drainReconstructedTerrain(Context& c) {
    auto* source = sources(c).terrainCapture;
    if (!source) return unavailable("world.drainReconstructedTerrain");
    NativePackets        packets;
    TerrainCaptureOutput out;
    source->drainReconstructedTerrain(packets, out.persistentChunks);
    out.packets = gamePackets(std::move(packets));
    if (!out.packets.empty() || !out.persistentChunks.empty())
        out.disposition = TerrainCaptureDisposition::ReconstructedImmediate;
    return out;
}
Status stageTerrainDimensionTransition(Context& c, std::int32_t id) {
    auto* source = sources(c).terrainCapture;
    if (!source) return unavailable("world.stageTerrainDimensionTransition");
    source->beginDimensionTransitionStaging(id);
    return okStatus();
}
Status abortTerrainDimensionStaging(Context& c) {
    auto* source = sources(c).terrainCapture;
    if (!source) return unavailable("world.abortTerrainDimensionStaging");
    source->abortDimensionTransitionStaging();
    return okStatus();
}
Status commitTerrainDimensionTransition(Context& c, std::int32_t id) {
    auto* source = sources(c).terrainCapture;
    if (!source) return unavailable("world.commitTerrainDimensionTransition");
    source->commitDimensionTransition(id);
    return okStatus();
}
Status clearTerrainCapture(Context& c) {
    auto* source = sources(c).terrainCapture;
    if (!source) return unavailable("world.clearTerrainCapture");
    source->clear();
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
    auto* source = sources(c).entitySampler;
    if (!source) return unavailable("world.observePacketForEntityUpdates");
    source->observePacketForPersistentUpdates(id, payload, dimension, nativeRemap(remap), staged);
    return okStatus();
}
Status promoteStagedEntityUpdates(Context& c, std::int32_t id) {
    auto* source = sources(c).entitySampler;
    if (!source) return unavailable("world.promoteStagedEntityUpdates");
    source->promoteStagedPersistentUpdates(id);
    return okStatus();
}
Status discardStagedEntityUpdates(Context& c, std::optional<std::int32_t> id) {
    auto* source = sources(c).entitySampler;
    if (!source) return unavailable("world.discardStagedEntityUpdates");
    source->discardStagedPersistentUpdates(id);
    return okStatus();
}
Status clearEntitySamplingCaches(Context& c) {
    auto* source = sources(c).entitySampler;
    if (!source) return unavailable("world.clearEntitySamplingCaches");
    source->clearTickStateCaches();
    return okStatus();
}
Result<RecordingTickDeltaData> drainPersistentEntityUpdates(Context& c) {
    auto* source = sources(c).entitySampler;
    if (!source) return unavailable("world.drainPersistentEntityUpdates");
    ports::RecordingTickDelta delta;
    source->drainPersistentUpdates(delta);
    return gameDelta(std::move(delta));
}
Result<RecordingTickDeltaData>
collectLiveEntityDelta(Context& c, WorldGuard guard, const ActorPoseSample* pinned, const LocalPlayerRemapData& remap) {
    auto* source = liveSources(c, guard).entitySampler;
    if (!source) return unavailable("world.collectLiveEntityDelta");
    ports::RecordingTickDelta delta;
    ports::LivePose           pose;
    if (pinned) pose = convertPose<ports::LivePose>(*pinned);
    source->collectLiveEntityDelta(delta, pinned ? &pose : nullptr, nativeRemap(remap));
    return gameDelta(std::move(delta));
}

Status launchReplayWorld(Context& c, const LaunchWorldRequest& request) {
    constexpr auto name = "world.launchReplayWorld";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    auto* launch = b->replayPorts.worldLaunch;
    if (!launch || !launch->isWorldLaunchReady()) return unavailable(name);
    if (request.worldName.empty() || request.levelId.empty()) return invalid(name);
    {
        std::lock_guard lock(c.mutex);
        if (c.replay.packFailure) return rejected(name, "Resource packs not mounted");
        if (c.replay.launch.outcome == LaunchWorldOutcome::Pending
            || c.replay.launch.outcome == LaunchWorldOutcome::Ready)
            return busy(name);
    }
    if (!request.replayFilePath.empty()) {
        auto result = system::prepareArchive(c, b, request.replayFilePath, request.enableServerResourcePacks, true);
        if (!isOk(result)) return result;
        if (replayBound(c) != b.binding) return unavailable(name);
    }
    core::replay::ReplayWorldSpec spec{
        request.worldName,
        request.spawnX,
        request.spawnY,
        request.spawnZ,
        request.worldTime,
        request.seed,
        request.voidGenerator,
        request.networkVersion,
        system::stagingPath(request.replayFilePath)
    };
    std::string reason;
    bool        accepted = launch->enterReplayWorld(spec, &reason);
    std::string levelId  = request.levelId;
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
    if (auto* native = nativeContext(*b.binding)) levelId = native->replayLevelId();
#endif
    std::lock_guard lock(c.mutex);
    if (b.binding != c.replayBindings) return unavailable(name);
    c.replay.launch = {accepted ? LaunchWorldOutcome::Pending : LaunchWorldOutcome::Failed, reason, std::move(levelId)};
    if (!accepted) return rejected(name, std::move(reason));
    return okStatus();
}
LaunchWorldStatus launchWorldStatus(Context& c) {
    auto b = accessReplay(c, "world.launchWorldStatus");
    if (!b || !b->replayPorts.worldLaunch) return {LaunchWorldOutcome::Failed, "Replay launch unavailable", {}};
    auto& launch = *b->replayPorts.worldLaunch;
    launch.tickWorldLaunch();
    auto            state    = launch.observeWorldLaunchState();
    auto            identity = b->runtime->activeWorldIdentity();
    std::lock_guard lock(c.mutex);
    if (b.binding != c.replayBindings) return {LaunchWorldOutcome::Failed, "Replay detached", {}};
    auto& result = c.replay.launch;
    if (state.failed) {
        result.outcome = LaunchWorldOutcome::Failed;
        if (result.error.empty()) result.error = "Native launch failed";
    } else if (state.joined && !state.cleanupPending) {
        result.outcome = state.networkReady ? LaunchWorldOutcome::Ready : LaunchWorldOutcome::Pending;
        if (!identity.levelId.empty()) result.levelId = std::move(identity.levelId);
    }
    return result;
}
Status cancelWorldLaunch(Context& c) {
    constexpr auto name = "world.cancelWorldLaunch";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    if (!b->replayPorts.worldLaunch) return unavailable(name);
    b->replayPorts.worldLaunch->cancelPendingWorldLaunch();
    std::lock_guard lock(c.mutex);
    if (b.binding == c.replayBindings && c.replay.launch.outcome == LaunchWorldOutcome::Pending) c.replay.launch = {};
    return okStatus();
}
Status deleteReplayWorld(Context& c, std::string_view id) {
    constexpr auto name = "world.deleteReplayWorld";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    if (id.empty() || id.find_first_of("/\\:") != std::string_view::npos || id == "." || id == "..")
        return invalid(name);
    if (!b->runtime->isLeaveWorldDone()) return busy(name);
    if (auto* launch = b->replayPorts.worldLaunch) {
        {
            std::lock_guard lock(c.mutex);
            if (c.replay.launch.levelId != id) return stale(name);
        }
        // The Windows launcher owns deletion of its generated level, including deferred cleanup.
        launch->tickWorldLaunch();
        if (launch->observeWorldLaunchState().cleanupPending) return busy(name);
        return okStatus();
    }
    auto root = b->runtime->worldsRootPath();
    if (root.empty()) return unavailable(name);
    if (!core::replay::isReplayWorldId(id)) return invalid(name);
    b->runtime->deleteWorldAsync(std::string(id), std::move(root));
    return okStatus();
}
Status leaveReplayWorld(Context& c, WorldGuard guard) {
    constexpr auto name = "world.leaveReplayWorld";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!b->replayPorts.worldLaunch) return unavailable(name);
    {
        std::lock_guard lock(c.mutex);
        c.replay.cancel();
        auto levelId            = std::move(c.replay.launch.levelId);
        c.replay                = {};
        c.replay.launch.levelId = std::move(levelId);
    }
    b->replayPorts.worldLaunch->leaveReplayWorld();
    return okStatus();
}
Status changeDimension(Context& c, WorldGuard guard, const DimensionChangeRequest& request) {
    constexpr auto name = "world.changeDimension";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!finitePosition(request.spawnPos)) return invalid(name);
    if (!b->runtime->capabilities().dimensionChange) return unavailable(name);
    ports::DimensionTeleportRequest input;
    input.targetDimensionId       = request.targetDimensionId;
    input.relocateWithinDimension = guard.dimensionId == request.targetDimensionId;
    input.cancellation.state      = std::make_shared<std::atomic<bool>>(false);
    auto pose                     = b->runtime->readLivePose();
    pose.x                        = request.spawnPos.x;
    pose.y                        = request.spawnPos.y;
    pose.z                        = request.spawnPos.z;
    pose.valid = pose.hasPosition = true;
    input.targetPose              = pose;
    Ticket ticket;
    {
        std::lock_guard lock(c.mutex);
        c.replay.cancel();
        ticket                = c.issue();
        input.generation      = ticket.sequence;
        c.replay.cancellation = input.cancellation.state;
        c.replay.dimension    = {true, false, false, false, ticket.sequence, request.targetDimensionId, {}};
    }
    b->runtime->dimensionRuntime().requestDimensionTeleport(
        std::move(input),
        [weak = std::weak_ptr(c.lifetime), ticket](ports::DimensionTeleportResult result) {
            withContext(weak, ticket, [result](Context& target) {
                std::lock_guard lock(target.mutex);
                auto&           d = target.replay.dimension;
                if (!d.pending || d.generation != result.generation) return;
                d.pending   = false;
                d.completed = result.status == ports::DimensionTeleportStatus::Succeeded;
                d.failed    = !d.completed;
                if (d.failed)
                    d.error = result.status == ports::DimensionTeleportStatus::Cancelled ? "Teleport cancelled"
                                                                                         : "Teleport failed";
            });
        }
    );
    return okStatus();
}
DimensionChangeStatus dimensionChangeStatus(Context& c) {
    auto b = accessReplay(c, "world.dimensionChangeStatus");
    if (!b) return {false, false, true, false, 0, 0, b.error.reason};
    auto            snapshot = b->runtime->dimensionRuntime().readDimensionTransitionSnapshot();
    std::lock_guard lock(c.mutex);
    auto            result = c.replay.dimension;
    result.waitingForAck   = snapshot.waitingForAck;
    if (result.completed
        && (snapshot.localDimensionId != result.targetDimensionId || snapshot.waitingForAck
            || snapshot.loadingScreenVisible)) {
        result.completed = false;
        result.pending   = true;
    }
    return result;
}
Status retryDimensionChangeAck(Context& c, WorldGuard guard) {
    constexpr auto name = "world.retryDimensionChangeAck";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!b->runtime->dimensionRuntime().sendDimensionChangeAck()) return rejected(name);
    return okStatus();
}
Status cancelDimensionChange(Context& c) {
    auto b = accessReplay(c, "world.cancelDimensionChange");
    if (!b) return b.error;
    std::lock_guard lock(c.mutex);
    c.replay.cancel();
    return okStatus();
}
Status applyPersistentBlockUpdates(
    Context&                                      c,
    WorldGuard                                    guard,
    std::int32_t                                  dimension,
    const std::vector<PersistentBlockUpdateData>& updates
) {
    constexpr auto name = "world.applyPersistentBlockUpdates";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (guard.dimensionId != dimension) return invalid(name);
    if (!b->runtime->capabilities().persistentBlocks) return unavailable(name);
    core::format::PersistentBlockUpdates batch;
    batch.dimensionId = dimension;
    batch.entries.reserve(updates.size());
    for (const auto& u : updates) batch.entries.push_back({u.x, u.y, u.z, u.layer, u.blockNbt});
    auto result = b->runtime->applyPersistentBlockUpdatesOnGameThread(batch);
    if (result.dropped || result.filtered) return rejected(name, "Dropped or filtered persistent block updates");
    if (result.deferred) return busy(name);
    return okStatus();
}
Status
applyPersistentItemUpdate(Context& c, WorldGuard guard, std::int32_t dimension, const PersistentItemUpdateData& u) {
    constexpr auto name = "world.applyPersistentItemUpdate";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (guard.dimensionId != dimension || u.slot > PersistentItemSlotKind::ArmorBody) return invalid(name);
    if (!b->runtime->capabilities().persistentItems) return unavailable(name);
    if (!b->runtime->applyPersistentItemUpdateOnGameThread(
            {u.actorUniqueId,
             u.actorRuntimeId,
             static_cast<core::format::PersistentItemSlotKind>(u.slot),
             u.wasNonEmpty,
             u.itemNbt}
        ))
        return rejected(name);
    return okStatus();
}
Status applyEntityMoveSample(Context& c, WorldGuard guard, const EntityMoveSampleData& s) {
    constexpr auto name = "world.applyEntityMoveSample";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!b->replayPorts.entityView) return unavailable(name);
    if (!finitePosition({s.x, s.y, s.z}) || !std::isfinite(s.yaw) || !std::isfinite(s.pitch)
        || !std::isfinite(s.headYaw) || !std::isfinite(s.bodyYaw))
        return invalid(name);
    core::format::EntityMoveSample
        move{s.actorUniqueId, s.x, s.y, s.z, s.pitch, s.yaw, s.headYaw, s.bodyYaw, s.onGround, s.isPlayer};
    b->replayPorts.entityView->applyEntityMoves({&move, 1});
    return okStatus();
}
Status enqueueNativeSubChunkInjection(
    Context&                          c,
    WorldGuard                        guard,
    std::int32_t                      dimension,
    std::vector<SerializedPacketData> packets,
    bool                              snapshot
) {
    constexpr auto name = "world.enqueueNativeSubChunkInjection";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    auto* chunks = b->replayPorts.chunkInjection;
    if (!chunks) return unavailable(name);
    constexpr auto levelId = core::protocol::PacketIds::FullChunkData;
    constexpr auto subId   = core::protocol::PacketIds::SubChunkPacket;
    if (dimension != guard.dimensionId) return invalid(name);
    for (auto& p : packets)
        if ((p.packetId != levelId && p.packetId != subId) || p.payload.empty() || p.serializationMode)
            return invalid(name);
    if (snapshot) chunks->resetForSnapshot();
    using Applied = ports::INativeChunkInjection::ApplyResult;
    for (const auto& p : packets) {
        auto result = Applied::TargetBusy;
        if (p.packetId == levelId) {
            auto meta = chunks->decodeLevelChunkMeta(0, p.payload);
            if (meta.decoded && !meta.cacheEnabled && meta.clientNeedsToRequestSubchunks)
                result = chunks->applyRequestModeLevelChunkDirect(p.payload);
        } else {
            auto meta = chunks->decodeSubChunkMeta(0, p.payload);
            if (meta.decoded && !meta.cacheEnabled) result = chunks->applySubChunkDirect(p.payload);
        }
        if (result != Applied::Applied && !b->runtime->injectPacketOnGameThread(p.packetId, p.payload))
            return rejected(name);
    }
    return okStatus();
}
ChunkDrainStatus drainNativeChunkInjection(Context& c, std::optional<std::int64_t> deadlineSteadyNs, bool exportSeek) {
    auto b = accessReplay(c, "world.drainNativeChunkInjection");
    if (!b || !b->replayPorts.chunkInjection) return ChunkDrainStatus::Failed;
    using Clock = std::chrono::steady_clock;
    std::optional<Clock::time_point> deadline;
    if (deadlineSteadyNs)
        deadline.emplace(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(*deadlineSteadyNs)));
    return static_cast<ChunkDrainStatus>(b->replayPorts.chunkInjection->drainPendingInjection(deadline, exportSeek));
}
bool chunkInjectionHoldsReplay(Context& c) {
    auto b = accessReplay(c, "world.chunkInjectionHoldsReplay");
    return b && b->replayPorts.chunkInjection && b->replayPorts.chunkInjection->chunkInjectionHoldsReplay();
}
bool isChunkInjectionSettled(Context& c) {
    auto b = accessReplay(c, "world.isChunkInjectionSettled");
    return b && b->replayPorts.chunkInjection && b->replayPorts.chunkInjection->isReplaySettled();
}
Status flushNativeLandingChunks(Context& c, WorldGuard guard) {
    constexpr auto name = "world.flushNativeLandingChunks";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!b->replayPorts.chunkInjection) return unavailable(name);
    if (!b->replayPorts.chunkInjection->flushSeekLandingChunks()) return rejected(name);
    return okStatus();
}
Status cancelNativeChunkInjection(Context& c) {
    constexpr auto name = "world.cancelNativeChunkInjection";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    auto* chunks = b->replayPorts.chunkInjection;
    if (!chunks) return unavailable(name);
    chunks->clearPendingInjectionQueues();
    chunks->releaseRetainedChunks();
    return okStatus();
}
Status resetReplayWorldState(Context& c) {
    constexpr auto name = "world.resetReplayWorldState";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    auto p = b->replayPorts;
    if (!p.chunkInjection || !p.entityView) return unavailable(name);
    p.chunkInjection->resetForSnapshot();
    p.entityView->clearEntityVisibility();
    p.entityView->restoreObserverSkin();
    p.entityView->restoreFollowedPlayerHud();
    b->runtime->clearReplayParticles();
    std::optional<std::int64_t> old;
    {
        std::lock_guard lock(c.mutex);
        c.replay.cancel();
        old                 = std::exchange(c.replay.subject, std::nullopt);
        c.replay.visibility = {};
    }
    if (old) p.entityView->setSubjectHidden(*old, false);
    return okStatus();
}
Status holdItemUseBetweenTicks(Context& c, WorldGuard guard) {
    constexpr auto name = "world.holdItemUseBetweenTicks";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!b->replayPorts.entityView) return unavailable(name);
    b->replayPorts.entityView->holdItemUseBetweenTicks();
    return okStatus();
}
Status setSeekBulkCatchUp(Context& c, bool active) {
    constexpr auto name = "world.setSeekBulkCatchUp";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    if (!b->replayPorts.chunkInjection) return unavailable(name);
    b->replayPorts.chunkInjection->setNativeChunkSuppression(active);
    return okStatus();
}
Status injectSubChunk(Context& c, WorldGuard guard, const SubChunkPayload& payload) {
    if (payload.serializedBytes.empty() || !payload.heightMapBytes.empty()) return invalid("world.injectSubChunk");
    return enqueueNativeSubChunkInjection(
        c,
        guard,
        payload.dimensionId,
        {
            {core::protocol::PacketIds::SubChunkPacket,
             std::string(payload.serializedBytes.begin(), payload.serializedBytes.end()),
             {}}
    },
        false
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
namespace {
std::optional<std::int64_t> actorChoice(std::string_view key) {
    if (!key.starts_with("entity:")) return {};
    key.remove_prefix(7);
    std::int64_t id{};
    auto [end, ec] = std::from_chars(key.data(), key.data() + key.size(), id);
    if (ec != std::errc{} || end != key.data() + key.size()) return {};
    return id;
}
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
Actor* findActor(const ReplayBindings& b, std::uint64_t id) {
    auto* native = nativeContext(b);
    auto* level  = native ? native->replayLevel() : nullptr;
    auto* player = native ? native->refreshReplayPlayerAndDimension() : nullptr;
    if (level && player)
        for (auto* actor : level->getRuntimeActorList())
            if (actor && actor->getDimensionId() == player->getDimensionId()
                && static_cast<std::uint64_t>(actor->getRuntimeID().rawID) == id)
                return actor;
    return nullptr;
}
#endif
std::optional<std::int64_t> actorId(const ReplayBindings& b, std::uint64_t id) {
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
    if (auto* actor = findActor(b, id)) return actor->getOrCreateUniqueID().rawID;
#endif
    auto local = b.runtime->readLocalIdentity();
    if (local.runtimeId == id) return local.uniqueId;
    return {};
}
} // namespace
Result<std::vector<LiveActorSnapshot>> enumerateLiveActors(Context& c, WorldGuard guard) {
    constexpr auto name = "world.enumerateLiveActors";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    std::vector<LiveActorSnapshot> out;
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
    if (auto* native = nativeContext(*b.binding)) {
        auto* level  = native->replayLevel();
        auto* player = native->refreshReplayPlayerAndDimension();
        if (!level || !player) return unavailable(name);
        for (auto* actor : level->getRuntimeActorList()) {
            if (!actor || actor->getDimensionId() != player->getDimensionId()) continue;
            auto pos  = actor->getPosition();
            auto rot  = actor->getRotation();
            auto head = actor->getEntityContext().tryGetComponent<ActorHeadRotationComponent>();
            out.push_back({
                actor->getOrCreateUniqueID().rawID,
                static_cast<std::uint64_t>(actor->getRuntimeID().rawID),
                guard.dimensionId,
                actor->getTypeName(),
                actor->getNameTag(),
                {pos.x, pos.y, pos.z},
                rot.y,
                rot.x,
                head ? static_cast<float>(head->mYHeadRot) : rot.y,
                actor->isPlayer()
            });
        }
        return out;
    }
#endif
    for (const auto& e : b->runtime->queryWorldEntities())
        out.push_back({
            actorChoice(e.choice).value_or(0),
            0,
            guard.dimensionId,
            {},
            e.label,
            {e.x, e.y, e.z},
            0,
            0,
            0,
            e.player
        });
    return out;
}
Status resetEntityInterpolation(Context& c, WorldGuard guard, std::uint64_t runtimeId) {
    constexpr auto name = "world.resetEntityInterpolation";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!runtimeId) return invalid(name);
    if (!b->replayPorts.entityView) return unavailable(name);
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
    if (auto* actor = findActor(*b.binding, runtimeId)) {
        auto strict = actor->getLevel().fetchStrictEntity(actor->getOrCreateUniqueID(), false);
        auto entity = *strict.mEntity;
        if (entity.isNull()) return unavailable(name);
        visuals::removeReplayEntityPose({strict.mRegistryId, entity.mRawId});
        auto& parts                              = actor->mBuiltInComponents;
        parts->mStateVectorComponent->mPosPrev   = actor->getPosition();
        parts->mActorRotationComponent->mRotPrev = actor->getRotation();
        if (auto interp = actor->getEntityContext().tryGetComponent<MovementInterpolatorComponent>()) {
            *interp->mPos          = actor->getPosition();
            *interp->mRot          = actor->getRotation();
            interp->mPositionSteps = 0;
            interp->mRotationSteps = 0;
            interp->mHeadYawSteps  = 0;
        }
        actor->getEntityContext().removeComponent<MovementWasCorrectedComponent>();
        return okStatus();
    }
#endif
    return unavailable(name);
}
Result<Ticket> requestBlockPick(Context& c, WorldGuard guard, core::model::Vec3 start, core::model::Vec3 end) {
    constexpr auto name = "world.requestBlockPick";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    auto* camera = b->replayPorts.observerCamera;
    if (!camera || !b->runtime->capabilities().blockRaycast) return unavailable(name);
    float dx = end.x - start.x, dy = end.y - start.y, dz = end.z - start.z;
    float length = static_cast<float>(std::hypot(dx, dy, dz));
    if (!std::isfinite(length) || length <= 0) return invalid(name);
    // The game thread can resolve the ray synchronously. The ticket owns its terminal result.
    auto hit = camera->pickBlock({start.x, start.y, start.z}, {dx / length, dy / length, dz / length}, length);
    BlockPickResult result;
    if (hit) result = {true, (*hit)[0], (*hit)[1], (*hit)[2], -1, {}};
    std::lock_guard lock(c.mutex);
    if (c.released || c.tasks.closed || b.binding != c.replayBindings) return closed(name);
    if (guard != c.session.guard) return stale(name);
    if (c.picks.size() >= queueLimit) return busy(name);
    auto ticket = c.issue();
    c.picks.push_back({ticket, Result<BlockPickResult>{result}});
    return ticket;
}
Result<BlockPickResult> pollBlockPickResult(Context& c, Ticket ticket) {
    std::lock_guard lock(c.mutex);
    if (c.released || !c.replayBindings || !c.replayBindings->replayPorts.observerCamera)
        return unavailable("world.pollBlockPickResult");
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
namespace {
keyframe::CameraRenderState renderPose(const CameraPose& pose) {
    return {pose.position.x, pose.position.y, pose.position.z, pose.yaw, pose.pitch, pose.roll, pose.fov};
}
void perspective(ports::INativeObserverCamera& camera, bool thirdPerson) {
    using P = ports::INativeObserverCamera::Perspective;
    camera.setPerspective(thirdPerson ? P::ThirdPersonBack : P::FirstPerson);
}
void mirror(ports::INativeEntityView& view, std::int64_t id, bool skin, bool hud) {
    if (skin) view.applyObserverSkin(id);
    else view.restoreObserverSkin();
    if (hud) {
        view.syncFollowedPlayerHud(id);
        view.syncFollowedPlayerHotbar(id);
    } else view.restoreFollowedPlayerHud();
}
} // namespace
Status setCameraOverride(Context& c, WorldGuard guard, const CameraPose& pose) {
    constexpr auto name = "view.setCameraOverride";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!validCameraPose(pose)) return invalid(name);
    auto* camera = b->replayPorts.observerCamera;
    if (!camera || (pose.roll != 0 && !b->runtime->capabilities().cameraRoll)) return unavailable(name);
    camera->pinCameraForRender(renderPose(pose));
    camera->setCameraRoll(pose.roll);
    return okStatus();
}
Status clearCameraOverride(Context& c, WorldGuard guard) {
    constexpr auto name = "view.clearCameraOverride";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    auto* camera = b->replayPorts.observerCamera;
    if (!camera) return unavailable(name);
    camera->setCameraRoll(0);
    camera->invalidateObserverServerSync();
    b->runtime->clearCameraOverride();
    return okStatus();
}
Result<CameraPose> liveCameraPose(Context& c, WorldGuard guard) {
    constexpr auto name = "view.liveCameraPose";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    auto p = b->runtime->readLivePose();
    if (!p.isComplete()) return unavailable(name);
    return CameraPose{
        {p.x, p.y, p.z},
        p.yaw,
        p.pitch,
        0,
        p.fov,
        true
    };
}
Result<CameraPose> captureClientCamera(Context& c, WorldGuard guard) {
    constexpr auto name = "view.captureClientCamera";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!b->replayPorts.observerCamera) return unavailable(name);
    auto sample = b->replayPorts.observerCamera->captureClientCamera();
    if (!sample) return unavailable(name);
    auto p = sample->toRenderState();
    return CameraPose{
        {p.x, p.y, p.z},
        p.yaw,
        p.pitch,
        p.roll,
        p.fov,
        true
    };
}
Result<core::model::Vec3>
clipCameraRay(Context& c, WorldGuard guard, core::model::Vec3 anchor, core::model::Vec3 target) {
    constexpr auto name = "view.clipCameraRay";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!finitePosition(anchor) || !finitePosition(target)) return invalid(name);
    if (!b->replayPorts.observerCamera) return unavailable(name);
    return b->replayPorts.observerCamera->clipCameraRay(anchor, target);
}
Status setObserverPosition(Context& c, WorldGuard guard, const CameraPose& pose) {
    constexpr auto name = "view.setObserverPosition";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!validCameraPose(pose)) return invalid(name);
    auto* camera = b->replayPorts.observerCamera;
    if (!camera) return unavailable(name);
    camera->setObserverPose(renderPose(pose));
    camera->pinCameraForRender(renderPose(pose));
    return okStatus();
}
Status setThirdPerson(Context& c, WorldGuard guard, bool enabled) {
    constexpr auto name = "view.setThirdPerson";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!b->replayPorts.observerCamera) return unavailable(name);
    perspective(*b->replayPorts.observerCamera, enabled);
    return okStatus();
}
Status setFollowPresentation(Context& c, WorldGuard guard, const FollowPresentationState& state) {
    constexpr auto name = "view.setFollowPresentation";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    auto* camera   = b->replayPorts.observerCamera;
    auto* entities = b->replayPorts.entityView;
    if (!camera || !entities) return unavailable(name);
    auto                        id = state.followActive ? state.subjectActorId : std::nullopt;
    std::optional<std::int64_t> previous;
    {
        std::lock_guard lock(c.mutex);
        previous = std::exchange(c.replay.subject, id);
    }
    if (previous && previous != id) {
        entities->setSubjectHidden(*previous, false);
        mirror(*entities, 0, false, false);
        camera->invalidateObserverServerSync();
    }
    if (id) {
        if (previous != id) mirror(*entities, *id, true, true);
        entities->setSubjectHidden(*id, !state.thirdPerson);
    }
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
    if (auto* native = nativeContext(*b.binding)) {
        auto render               = native->snapshotObserverRenderState();
        render.followViewActive   = state.followActive;
        render.effectiveSubjectId = id;
        render.followingRecorder  = state.followingRecorder;
        render.thirdPerson        = state.thirdPerson;
        native->publishObserverRenderState(std::move(render));
        visuals::setReplaySubjectThirdPerson(state.thirdPerson);
    }
#endif
    perspective(*camera, state.thirdPerson);
    return okStatus();
}
Status setParticlesHidden(Context& c, WorldGuard guard, bool hidden) {
    constexpr auto name = "view.setParticlesHidden";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!b->replayPorts.observerCamera || (hidden && !b->runtime->capabilities().hideParticles))
        return unavailable(name);
    b->replayPorts.observerCamera->setHideParticles(hidden);
    return okStatus();
}
Status clearParticles(Context& c, WorldGuard guard) {
    auto b = accessReplay(c, "view.clearParticles", guard);
    if (!b) return b.error;
    b->runtime->clearReplayParticles();
    return okStatus();
}
Status setParticleAgingPaused(Context& c, WorldGuard guard, bool paused) {
    constexpr auto name = "view.setParticleAgingPaused";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!b->runtime->capabilities().particleAging) return unavailable(name);
    // Native particle advancement is explicitly driven one replay tick at a time.
    std::lock_guard lock(c.mutex);
    if (paused) c.replay.particleClock.reset();
    else c.replay.particleClock = guard;
    return okStatus();
}
ScreenState queryScreenState(Context& c) {
    auto b = accessReplay(c, "view.queryScreenState");
    if (!b) return {};
    auto            screen  = b->runtime->topScreenName();
    bool            open    = !screen.empty() && screen != "hud_screen";
    bool            preview = core::replay::isReplayPoppableScreen(screen);
    std::lock_guard lock(c.mutex);
    return {open, open && preview && c.replay.preview, std::move(screen)};
}
Status setScreenPreviewActive(Context& c, bool active) {
    constexpr auto name = "view.setScreenPreviewActive";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    if (active && !b->runtime->capabilities().screenPreview) return unavailable(name);
    if (!b->runtime->setContainerKeepOpen(active)) return rejected(name);
    std::lock_guard lock(c.mutex);
    c.replay.preview = active;
    return okStatus();
}
Status setEntityVisibility(Context& c, WorldGuard guard, std::uint64_t runtimeId, bool visible) {
    constexpr auto name = "view.setEntityVisibility";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!runtimeId) return invalid(name);
    auto* entities = b->replayPorts.entityView;
    if (!entities) return unavailable(name);
    auto id = world::actorId(*b.binding, runtimeId);
    if (!id) return unavailable(name);
    core::replay::EntityVisibilityState state;
    {
        std::lock_guard lock(c.mutex);
        if (guard != c.replay.visibilityGuard) c.replay.visibility = {};
        c.replay.visibilityGuard = guard;
        if (visible) c.replay.visibility.hiddenUniqueIds.erase(*id);
        else c.replay.visibility.hiddenUniqueIds.insert(*id);
        state = c.replay.visibility;
    }
    entities->setEntityVisibility(state);
    return okStatus();
}
Status clearEntityVisibility(Context& c) {
    constexpr auto name = "view.clearEntityVisibility";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    if (!b->replayPorts.entityView) return unavailable(name);
    b->replayPorts.entityView->clearEntityVisibility();
    std::lock_guard lock(c.mutex);
    c.replay.visibility = {};
    return okStatus();
}
Result<ViewRotation> readLocalViewRotation(Context& c, WorldGuard guard) {
    auto* source = liveSources(c, guard).viewSampler;
    if (!source) return unavailable("view.readLocalViewRotation");
    auto rotation = source->readLocalViewRotation();
    return ViewRotation{rotation.pitch, rotation.yaw, rotation.valid};
}
int localViewSampleRate(Context& c) {
    auto* source = sources(c).viewSampler;
    return source ? source->localViewSampleRate() : 0;
}
Result<std::optional<RecordingCameraSample>>
captureRecordingCameraSample(Context& c, WorldGuard guard, const CameraPose* pinnedPose) {
    auto* source = liveSources(c, guard).viewSampler;
    if (!source) return unavailable("view.captureRecordingCameraSample");
    ports::LivePose pose;
    if (pinnedPose) {
        if (!validCameraPose(*pinnedPose) || pinnedPose->roll != 0) return invalid("view.captureRecordingCameraSample");
        const auto& p = *pinnedPose;
        pose          = {p.position.x, p.position.y, p.position.z, p.yaw, p.pitch, p.fov, p.valid, true, true, true};
    }
    auto                                 sample = source->captureCameraSample(pinnedPose ? &pose : nullptr);
    std::optional<RecordingCameraSample> out;
    if (sample) out = convertCamera<RecordingCameraSample>(*sample);
    return out;
}
Status resetRecordingCameraSampleCache(Context& c) {
    auto* source = sources(c).viewSampler;
    if (!source) return unavailable("view.resetRecordingCameraSampleCache");
    source->resetCameraSampleCache();
    return okStatus();
}
Status resetMovementCorrection(Context& c, WorldGuard guard) {
    constexpr auto name = "view.resetMovementCorrection";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!b->replayPorts.observerCamera) return unavailable(name);
    b->replayPorts.observerCamera->invalidateObserverServerSync();
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
    if (auto* native = nativeContext(*b.binding)) {
        auto* player = native->refreshReplayPlayerAndDimension();
        if (!player) return unavailable(name);
        player->getEntityContext().removeComponent<MovementWasCorrectedComponent>();
    }
#endif
    return okStatus();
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
Status setForceHideHud(Context& c, bool hidden) {
    auto b = accessReplay(c, "view.setForceHideHud");
    if (!b) return b.error;
    b->runtime->setHudHidden(hidden);
    return okStatus();
}
Status setSceneVisibility(Context& c, WorldGuard guard, const core::model::SceneVisibility& visibility) {
    constexpr auto name = "view.setSceneVisibility";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    auto* entities = b->replayPorts.entityView;
    if (!entities) return unavailable(name);
    const auto& keys = visibility.hiddenEntities;
    if (!std::ranges::is_sorted(keys) || std::ranges::adjacent_find(keys) != keys.end()) return invalid(name);
    auto resolve = [&](std::string_view key) -> std::optional<std::int64_t> {
        if (auto id = world::actorChoice(key)) return id;
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
        if (auto* native = nativeContext(*b.binding)) {
            if (key.empty()) {
                std::lock_guard lock(native->stateMutex);
                if (native->recordedLocalPlayerId) return native->recordedLocalPlayerId->rawID;
            } else if (auto* level = native->replayLevel()) {
                for (auto* actor : level->getRuntimeActorList()) {
                    if (actor && actor->isPlayer() && static_cast<Player const&>(*actor).getUuid().asString() == key)
                        return actor->getOrCreateUniqueID().rawID;
                }
            }
        }
#endif
        return {};
    };
    core::replay::EntityVisibilityDiff diff;
    auto                               state = diff.computeUpdate(visibility, guard.generation, resolve);
    if (!state) return rejected(name);
    entities->setEntityVisibility(*state);
    std::lock_guard lock(c.mutex);
    c.replay.visibilityGuard = guard;
    c.replay.visibility      = std::move(*state);
    return okStatus();
}
Status setSubjectHidden(Context& c, WorldGuard guard, std::uint64_t runtimeId, bool hidden) {
    constexpr auto name = "view.setSubjectHidden";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!runtimeId) return invalid(name);
    if (!b->replayPorts.entityView || (hidden && !b->runtime->capabilities().subjectHiding)) return unavailable(name);
    auto id = world::actorId(*b.binding, runtimeId);
    if (!id) return unavailable(name);
    b->replayPorts.entityView->setSubjectHidden(*id, hidden);
    return okStatus();
}
Status setObserverSkinAndHud(Context& c, WorldGuard guard, const SubjectSkinHudState& state) {
    constexpr auto name = "view.setObserverSkinAndHud";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    if (!b->replayPorts.entityView) return unavailable(name);
    std::optional<std::int64_t> id;
    if (state.mirrorSkin || state.mirrorHud) {
        if (!state.followedRuntimeId) return invalid(name);
        id = world::actorId(*b.binding, state.followedRuntimeId);
        if (!id) return unavailable(name);
    }
    mirror(*b->replayPorts.entityView, id.value_or(0), state.mirrorSkin, state.mirrorHud);
    return okStatus();
}
Status setFirstPersonHandsVisible(Context& c, WorldGuard guard, bool visible) {
    constexpr auto name = "view.setFirstPersonHandsVisible";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
    if (b->replayPorts.entityView && nativeContext(*b.binding) && visuals::isReplayFirstPersonHandsInstalled()
        && visuals::isReplaySubjectFollowed()) {
        visuals::setReplaySubjectThirdPerson(!visible);
        return okStatus();
    }
#else
    (void)visible;
#endif
    return unavailable(name);
}
Status applyWorldEnvironment(Context& c, WorldGuard guard, const WorldEnvironmentState& state) {
    constexpr auto name = "view.applyWorldEnvironment";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    auto valid = [](std::optional<float> value) { return !value || (*value >= 0 && *value <= 1); };
    if (!valid(state.rainLevel) || !valid(state.lightningLevel) || !valid(state.partialTickOverride)
        || (state.solidSkyColor && !finitePosition(*state.solidSkyColor)))
        return invalid(name);
    auto* camera  = b->replayPorts.observerCamera;
    auto& runtime = *b->runtime;
    auto  caps    = runtime.capabilities();
    if (!camera || (state.solidSky && !caps.solidSky) || (state.hideParticles && !caps.hideParticles))
        return unavailable(name);
    std::optional<int>                  originalTime;
    std::optional<std::array<float, 3>> originalWeather;
#ifdef PLAYBACK_NATIVE_REPLAY_CONTEXT
    if (auto* native = nativeContext(*b.binding)) {
        auto* player = native->refreshReplayPlayerAndDimension();
        if (!player) return unavailable(name);
        originalTime = static_cast<int>(player->getLevel().getTime());
        auto& dim    = player->getDimension();
        if (dim.mHasWeather && dim.mWeather) {
            auto& weather   = *dim.mWeather.get();
            originalWeather = std::array<float, 3>{weather.mRainLevel, weather.mLightningLevel, weather.mFogLevel};
        }
    }
#endif
    {
        std::lock_guard lock(c.mutex);
        if (c.replay.environment != guard) {
            c.replay.environment = guard;
            c.replay.time        = originalTime;
            c.replay.weather     = originalWeather;
        } else {
            originalTime    = c.replay.time;
            originalWeather = c.replay.weather;
        }
    }
    auto                   identity = runtime.activeWorldIdentity();
    ports::WorldWriteGuard write{guard.generation, guard.sessionId, identity.levelId, identity.worldName};
    auto                   applied  = std::make_shared<std::atomic<bool>>(true);
    auto                   complete = [applied](bool ok) {
        if (!ok) applied->store(false);
    };
    runtime.setWorldEnvActive(true);
    auto ticks = state.timeOfDay.value_or(originalTime.value_or(0));
    if (state.timeOfDay || originalTime) {
        runtime.publishWorldTimeState(ticks, !state.stopDaylightCycle, state.partialTickOverride.value_or(0));
        runtime.applyWorldTimeAsync(ticks, complete, write);
    }
    runtime.publishWorldTimeOverride(state.timeOfDay);
    if (state.stopDaylightCycle) runtime.setDaylightCycleStoppedAsync(true, complete, write);
    using Weather  = core::replay::ReplayWeatherMode;
    auto levels    = originalWeather.value_or(std::array<float, 3>{});
    auto rain      = state.rainLevel.value_or(levels[0]);
    auto lightning = state.lightningLevel.value_or(levels[1]);
    runtime.publishWeatherOverride(
        !state.lockWeather ? Weather::Recorded
        : lightning > 0    ? Weather::Thunder
        : rain > 0         ? Weather::Rain
                           : Weather::Clear
    );
    if (state.rainLevel || state.lightningLevel || state.disableFog || state.lockWeather)
        runtime
            .pinWeatherAsync(rain, lightning, state.disableFog ? 0.0f : levels[2], state.disableFog, complete, write);
    auto channel = [](float value) { return static_cast<std::uint32_t>(std::clamp(value, 0.f, 1.f) * 255.f + 0.5f); };
    auto rgb     = state.solidSkyColor.value_or(core::model::Vec3{});
    camera->setSolidSky(state.solidSky, (channel(rgb.x) << 16) | (channel(rgb.y) << 8) | channel(rgb.z));
    camera->setHideParticles(state.hideParticles);
    if (!applied->load()) return rejected(name);
    return okStatus();
}
Status restoreWorldEnvironment(Context& c, WorldGuard guard) {
    constexpr auto name = "view.restoreWorldEnvironment";
    auto           b    = accessReplay(c, name, guard);
    if (!b) return b.error;
    auto* camera = b->replayPorts.observerCamera;
    if (!camera) return unavailable(name);
    std::optional<int>                  time;
    std::optional<std::array<float, 3>> weather;
    {
        std::lock_guard lock(c.mutex);
        if (c.replay.environment != guard) return okStatus();
        time    = c.replay.time;
        weather = c.replay.weather;
    }
    auto&                  runtime  = *b->runtime;
    auto                   identity = runtime.activeWorldIdentity();
    ports::WorldWriteGuard write{guard.generation, guard.sessionId, identity.levelId, identity.worldName};
    runtime.publishWorldTimeOverride({});
    runtime.publishWeatherOverride(core::replay::ReplayWeatherMode::Recorded);
    runtime.setWorldEnvActive(false);
    auto applied  = std::make_shared<std::atomic<bool>>(true);
    auto complete = [applied](bool ok) {
        if (!ok) applied->store(false);
    };
    if (time) runtime.applyWorldTimeAsync(*time, complete, write);
    if (weather) runtime.pinWeatherAsync((*weather)[0], (*weather)[1], (*weather)[2], true, complete, write);
    camera->setSolidSky(false, 0);
    camera->setHideParticles(false);
    if (!applied->load()) return rejected(name);
    std::lock_guard lock(c.mutex);
    c.replay.environment.reset();
    return okStatus();
}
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
bool canCaptureFrame(Context& c, bool forExport) {
    std::shared_ptr<const Bindings> b;
    {
        std::lock_guard lock(c.mutex);
        if (c.released || forExport) return false;
        b = c.bindings;
    }
    if (!b || !b->requestThumbnailCapture) return false;
    return b->hasThumbnailCapture ? b->hasThumbnailCapture() : true;
}
Result<Ticket>
requestFrameCapture(Context& c, FrameCaptureRequest request, std::function<void(FrameCaptureReceipt)> completion) {
    constexpr auto name = "render.requestFrameCapture";
    if (!completion || !request.targetWidth || !request.targetHeight
        || std::uint64_t{request.targetWidth} * request.targetHeight > SIZE_MAX / 4)
        return invalid(name);
    std::unique_lock lock(c.mutex);
    if (c.captures.closed) return closed(name);
    auto b = c.bindings;
    if (!b || !b->requestThumbnailCapture || request.forExport) return unavailable(name);
    if (c.captures.pending >= queueLimit) return busy(name);
    const Ticket ticket = c.issue();
    c.captures.items.emplace_back(ticket, request, std::move(completion));
    ++c.captures.pending;
    lock.unlock();
    auto done = [weak = std::weak_ptr(c.lifetime), ticket](FrameCaptureReceipt receipt) {
        withContext(weak, ticket, [&](Context& target) {
            std::unique_lock guard(target.mutex);
            auto&            queue = target.captures;
            auto             it    = std::ranges::find_if(queue.items, [ticket](const Context::Capture& item) {
                return item.ticket.sequence == ticket.sequence;
            });
            if (it == queue.items.end()) return;
            auto capture = std::move(*it);
            queue.items.erase(it);
            Dispatch dispatch(target, &queue.pending);
            guard.unlock();
            receipt.ticket     = ticket;
            receipt.frameIndex = capture.request.frameIndex;
            if (receipt.error.code == ErrorCode::None
                && (!receipt.width || !receipt.height || std::uint64_t{receipt.width} * receipt.height > SIZE_MAX / 4
                    || receipt.rgbaBytes.size() != std::size_t{receipt.width} * receipt.height * 4))
                receipt.error =
                    makeError(ErrorCode::Failed, version, "render.requestFrameCapture", "Invalid thumbnail buffer");
            if (receipt.error.code != ErrorCode::None) receipt.rgbaBytes.clear();
            capture.complete(std::move(receipt));
        });
    };
    bool accepted = false;
    try {
        accepted = b->requestThumbnailCapture(request.frameIndex, std::move(done));
    } catch (...) {}
    if (!accepted) {
        lock.lock();
        auto& items = c.captures.items;
        auto  it    = std::ranges::find_if(items, [ticket](const Context::Capture& item) {
            return item.ticket.sequence == ticket.sequence && item.ticket.generation == ticket.generation;
        });
        // A synchronous completion or a concurrent drain already committed this ticket.
        if (it == items.end()) return ticket;
        completion = std::move(it->complete);
        items.erase(it);
        --c.captures.pending;
        lock.unlock();
        return makeError(ErrorCode::Rejected, version, name, "Thumbnail request rejected");
    }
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
Status setListener(Context& c, const AudioListenerData& listener) {
    constexpr auto name = "audio.setListener";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    if (listener.valid && !finitePosition({listener.x, listener.y, listener.z})) return invalid(name);
    std::lock_guard lock(c.mutex);
    c.replay.listener = listener;
    return okStatus();
}
Status playMemorySound(Context& c, const MemorySoundPlayRequest& request) {
    constexpr auto name = "audio.playMemorySound";
    auto           b    = accessReplay(c, name);
    if (!b) return b.error;
    if (request.bytes.empty() || !std::isfinite(request.volume) || !std::isfinite(request.pitch) || request.volume < 0
        || request.pitch <= 0)
        return invalid(name);
    auto caps = b->runtime->capabilities();
    if (!caps.memoryAudio) return unavailable(name);
    AudioListenerData listener;
    {
        std::lock_guard lock(c.mutex);
        listener = c.replay.listener;
    }
    float distance = -1;
    bool  spatial  = request.is3D && caps.nativeSpatialAudio;
    if (!spatial && listener.valid && !listener.followingRecorder) {
        for (const auto& e : b->runtime->queryWorldEntities())
            if (e.recorder) {
                distance = static_cast<float>(std::hypot(listener.x - e.x, listener.y - e.y, listener.z - e.z));
                break;
            }
    }
    auto gain = core::replay::resolveMemorySoundEffectiveVolume(
        request.volume,
        !request.is3D && listener.followingRecorder,
        spatial,
        request.minDistance,
        request.maxDistance,
        distance
    );
    if (!gain) return okStatus();
    if (!b->runtime->playMemorySound(
            {request.soundName,
             request.contentHash,
             request.bytes.data(),
             request.bytes.size(),
             spatial,
             request.minDistance,
             request.maxDistance,
             *gain,
             request.pitch,
             request.useLegacyMaxDistance,
             request.isTTS}
        ))
        return rejected(name);
    return okStatus();
}
Status clearMemorySoundCache(Context& c) {
    auto b = accessReplay(c, "audio.clearMemorySoundCache");
    if (!b) return b.error;
    b->runtime->clearMemorySoundCache();
    return okStatus();
}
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

namespace playback::platform::windows::mc {
namespace {
void replaceReplayBindings(game::Context& c, game::ReplayPtr next) {
    {
        std::lock_guard lock(c.mutex);
        if (!next && !c.replayBindings) return;
        const bool resetSession =
            c.replayBindings
            && (!c.bindings || c.replay.isolated || c.replay.launch.outcome == game::world::LaunchWorldOutcome::Pending
                || c.replay.launch.outcome == game::world::LaunchWorldOutcome::Ready);
        c.replay.cancel();
        c.replay = {};
        c.replayBindings.swap(next);
        c.picks.clear();
        if (resetSession) {
            c.session                  = {};
            c.session.guard.generation = c.generation = game::nextGeneration.fetch_add(1, std::memory_order_relaxed);
        }
    }
    (void)game::client::sessionState(c);
    (void)game::client::refreshCapabilities(c, game::RefreshReason::Manual);
}
} // namespace
void attachWindowsReplayBindings(game::Context& c, WindowsReplayBindings bindings) {
    replaceReplayBindings(c, std::make_shared<const WindowsReplayBindings>(std::move(bindings)));
}
void detachWindowsReplayBindings(game::Context& c) { replaceReplayBindings(c, {}); }
void attachWindowsBindings(game::Context& c, WindowsRecordingBindings bindings) {
    auto next = std::make_shared<const WindowsRecordingBindings>(std::move(bindings));
    {
        std::lock_guard lock(c.mutex);
        c.bindings.swap(next);
        c.captureActive = c.capturePaused = false;
    }
    (void)game::client::sessionState(c);
    (void)game::client::refreshCapabilities(c, game::RefreshReason::Manual);
}
void detachWindowsBindings(game::Context& c) {
    std::shared_ptr<const WindowsRecordingBindings> old;
    std::unique_lock                                lock(c.mutex);
    if (!c.bindings) return;
    old.swap(c.bindings);
    if (c.replayBindings) {
        c.captureActive = c.capturePaused = false;
        lock.unlock();
        (void)game::client::sessionState(c);
        (void)game::client::refreshCapabilities(c, game::RefreshReason::Manual);
        return;
    }
    c.capabilities             = game::measured(c.capabilities.revision + 1);
    c.session                  = {};
    c.session.guard.generation = c.generation = game::nextGeneration.fetch_add(1, std::memory_order_relaxed);
    c.captureActive = c.capturePaused = false;
}
void dispatchClientTick(game::Context& c, const game::TickSample& sample) {
    std::optional<game::WorldGuard> clock;
    {
        std::lock_guard lock(c.mutex);
        clock = c.replay.particleClock;
    }
    if (clock && *clock == sample.guard) {
        auto b = game::accessReplay(c, "view.setParticleAgingPaused", clock);
        if (b && b->runtime->capabilities().particleAging) b->runtime->ageReplayParticles();
    }
    game::deliver(c, &game::IngressCallbacks::onClientTick, sample);
}
void dispatchClientUpdate(game::Context& c, const game::ClientUpdateSample& sample) {
    game::deliver(c, &game::IngressCallbacks::onClientUpdate, sample);
}
void dispatchPacket(game::Context& c, const game::PacketView& packet) {
    game::deliver(c, &game::IngressCallbacks::onPacket, packet);
}
void dispatchSessionChanged(game::Context& c, const game::SessionState& state) {
    auto                next = state;
    game::RefreshReason reason;
    {
        std::lock_guard lock(c.mutex);
        if ((!c.bindings && !c.replayBindings) || c.released
            || (state.guard.generation && state.guard.generation != c.generation))
            return;
        reason                 = !next.inWorld     ? game::RefreshReason::WorldLeave
                               : c.session.inWorld ? game::RefreshReason::DimensionChange
                                                   : game::RefreshReason::WorldEnter;
        next.guard.generation  = c.generation;
        next.guard.dimensionId = next.dimensionId;
        c.session              = next;
    }
    (void)game::client::refreshCapabilities(c, reason);
    game::deliver(c, &game::IngressCallbacks::onSessionChanged, next);
}
void dispatchDimensionTransitionPending(game::Context& c, std::int32_t id) {
    game::deliver(c, &game::IngressCallbacks::onDimensionTransitionPending, id);
}
void dispatchLocalViewFrame(game::Context& c, float alpha) {
    game::deliver(c, &game::IngressCallbacks::onLocalViewFrame, alpha);
}
void dispatchMemorySound(game::Context& c, const game::MemorySoundEvent& event) {
    game::deliver(c, &game::IngressCallbacks::onMemorySound, event);
}
void pumpPendingGameTasks(game::Context& c) {
    auto bindings = game::bound(c);
    if ((!bindings && !game::replayBound(c)) || !game::onGameThread(c, bindings)) return;
    std::unique_lock lock(c.mutex);
    const auto       cutoff = c.sequence;
    auto&            queue  = c.tasks;
    while (!queue.closed && !queue.items.empty() && queue.items.front().ticket.sequence <= cutoff) {
        auto task = std::move(queue.items.front());
        queue.items.pop_front();
        {
            game::Dispatch dispatch(c, &queue.pending);
            lock.unlock();
            auto outcome = game::TaskOutcome::Cancelled;
            try {
                if (game::client::sessionState(c).guard == task.guard) {
                    task.run();
                    outcome = game::TaskOutcome::Executed;
                }
            } catch (...) {
                // Still settle the ticket and continue processing the batch.
            }
            task.complete(outcome);
            task = {};
        }
        lock.lock();
    }
}
} // namespace playback::platform::windows::mc
