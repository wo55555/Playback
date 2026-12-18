#include "WindowsProviderBindings.h"
#include "playback/core/recording/RecordingSnapshotReadiness.h"
#include "playback/game/Audio.h"
#include "playback/game/Client.h"
#include "playback/game/Render.h"
#include "playback/game/View.h"
#include "playback/game/World.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <atomic>
#include <bit>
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
using Bindings                             = platform::windows::mc::WindowsRecordingBindings;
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

CapabilitySnapshot measured(std::uint64_t revision, const Bindings* bindings = nullptr) {
    auto state = [bindings](const char* name) {
        return CapabilityState{false, version, name, bindings ? pendingReason : "Windows bindings detached"};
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
    if (!bindings) return s;
    auto const& sources = bindings->recordingPorts;
    auto*       world   = sources.worldSnapshot;
    auto const  runtime = bindings->runtime ? bindings->runtime->capabilities() : ports::RuntimeCapabilities{};
    auto        set     = [](CapabilityState& target, bool available, const char* reason) {
        target.available = available;
        target.reason    = available ? "" : reason;
    };
    set(s.clientTick, runtime.clientTick, "Client tick hook unavailable");
    set(s.packetCapture, runtime.packetCapture && sources.captureEvents, "Network hook or capture events unavailable");
    set(s.packetCodec, runtime.packetCodec, "Packet codec unavailable");
    set(s.worldSnapshot, world != nullptr, "World snapshot source unavailable");
    set(s.persistentChunks,
        world && world->supportsPersistentCrossVersion(),
        "Snapshot source lacks persistent chunks");
    set(s.asyncExport, world && world->supportsAsyncExport(), "Snapshot source lacks asynchronous export");
    set(s.resourcePacks, runtime.resourcePacks && sources.resourcePackSource, "Pack repository or source unavailable");
    set(s.packEmbedding, runtime.packEmbedding && sources.resourcePackSource, "Pack cache or source unavailable");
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
    bool                            captureActive{};
    bool                            capturePaused{};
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

ports::NativeRecordingPorts sources(Context& c) {
    auto b = bound(c);
    return b ? b->recordingPorts : ports::NativeRecordingPorts{};
}

bool onGameThread(Context& c, const std::shared_ptr<const Bindings>& b) {
    if (b && b->isOnGameThread) return b->isOnGameThread();
    if (b && b->runtime) return b->runtime->isOnGameThread();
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
    if (!c.bindings || c.released || !callbacks || !(callbacks.get()->*member)) return;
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
Result<StoragePaths> storagePaths(Context&) {
    auto& host = ports::platformHost();
    auto  root = host.dataDir();
    if (root.empty()) return unavailable("system.storagePaths");
    auto utf8 = [](const std::filesystem::path& path) {
        auto bytes = path.u8string();
        return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    return StoragePaths{utf8(root), utf8(root / "replays"), utf8(root / "cache"), utf8(host.configDir())};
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
Result<std::vector<ResourcePackEntry>> activeResourcePacks(Context&) { return unavailable("system.resourcePacks"); }
Result<ResourcePackMountReport>        mountResourcePacks(Context&, const std::vector<ResourcePackEntry>& packs) {
    for (const auto& pack : packs)
        if (pack.uuid.empty() || pack.version.empty() || pack.path.empty()) return invalid("system.resourcePacks");
    return unavailable("system.resourcePacks");
}
Status unmountResourcePacks(Context&) { return unavailable("system.resourcePacks"); }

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
    const bool gameThread = onGameThread(c, b);
    if (gameThread) (void)client::sessionState(c);
    std::list<Context::Task> evicted;
    std::unique_lock         lock(c.mutex);
    auto&                    queue = c.tasks;
    if (guard != c.session.guard) return stale(name);
    if (queue.closed || c.released) return closed(name);
    if (!b || b != c.bindings || (!b->enqueueGameThread && !b->runtime && !gameThread)) return unavailable(name);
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
        if (b->enqueueGameThread) b->enqueueGameThread(std::move(wake));
        else if (b->runtime) b->runtime->enqueueGameThread(std::move(wake));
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
    lock.unlock();
    auto snapshot = measured(0, b.get());
    lock.lock();
    if (c.released || c.bindings != b) return closed("client.refreshCapabilities");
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
    auto b = bound(c);
    if (!b || !b->runtime || !onGameThread(c, b)) {
        std::lock_guard lock(c.mutex);
        return c.session;
    }
    auto&        runtime = *b->runtime;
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
    state.networkReady      = b->networkReady
                                ? b->networkReady()
                                : dim.clientAvailable && (state.inServer || state.inWorld) && !dim.waitingForAck;
    state.guard.dimensionId = state.dimensionId = dim.localDimensionId;
    auto info                    = core::recording::resolveRecordingDimensionInfo(state.dimensionId, &dim);
    state.dimensionMinHeight     = dim.dimensionMinHeight.value_or(info.minHeight);
    state.dimensionMaxHeight     = dim.dimensionMaxHeight.value_or(info.maxHeight);
    state.dimensionName          = dim.dimensionName.empty() ? info.name : dim.dimensionName;
    state.degradedDimensionRange = info.degradedDimensionRange;
    state.worldName              = runtime.activeWorldIdentity().worldName;
    if (state.worldName.empty() && b->recordingPorts.worldSnapshot)
        state.worldName = b->recordingPorts.worldSnapshot->currentWorldName();
    auto identity              = runtime.readLocalIdentity();
    state.localIdentityTrusted = identity.isValid() && identity.worldSessionId == state.guard.sessionId;
    if (identity.worldSessionId == state.guard.sessionId) {
        state.localActorId   = identity.uniqueId.value_or(0);
        state.localRuntimeId = identity.runtimeId.value_or(0);
        if (identity.uuid) state.localPlayerUuid = std::bit_cast<UuidBytes>(*identity.uuid);
    }
    std::lock_guard lock(c.mutex);
    if (b == c.bindings && !c.released) {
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
    auto b = bound(c);
    if (!b || !b->runtime) return unavailable("client.setReplayIsolation");
    const bool joined = enabled && b->runtime->isInWorld();
    b->runtime->setReplayIsolation(enabled, joined, joined);
    return okStatus();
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
Status sendPacketToClient(Context& c, WorldGuard guard, std::uint32_t, const std::uint8_t* data, std::size_t size) {
    return guarded(c, guard, "client.sendPacketToClient", data && size);
}
Status releaseResources(Context& c) {
    if (!onGameThread(c, bound(c))) return wrongThread("client.releaseResources");
    std::lock_guard lock(c.mutex);
    if (!c.settled() || c.ingress || !c.overlays.empty() || c.savedGain || c.exportClock)
        return busy("client.releaseResources");
    c.released     = true;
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
    std::lock_guard                                 lock(c.mutex);
    if (!c.bindings) return;
    old.swap(c.bindings);
    c.capabilities             = game::measured(c.capabilities.revision + 1);
    c.session                  = {};
    c.session.guard.generation = c.generation = game::nextGeneration.fetch_add(1, std::memory_order_relaxed);
    c.captureActive = c.capturePaused = false;
}
void dispatchClientTick(game::Context& c, const game::TickSample& sample) {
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
        if (!c.bindings || c.released || (state.guard.generation && state.guard.generation != c.generation)) return;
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
    if (!bindings || !game::onGameThread(c, bindings)) return;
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
