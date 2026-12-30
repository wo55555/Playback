#include "FakeGame.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/ui/HostUi.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <set>
#include <thread>
#include <tuple>
#include <utility>

#ifndef PLAYBACK_UI_PREVIEW_REPO_ROOT
namespace playback::editor::graphics {
IOverlayRenderer& overlayRenderer() {
    struct FakeOverlayRenderer final : IOverlayRenderer {
        void setContext(state::EditorContext*) override {}
        void requestReplayThumbnailCapture() override {}
        bool saveReplayThumbnail(std::filesystem::path const&) override { return false; }
        void* acquireReplayThumbnailTexture(std::filesystem::path const&) override { return nullptr; }
    };
    static FakeOverlayRenderer renderer;
    return renderer;
}
} // namespace playback::editor::graphics
#endif

namespace playback::game {
namespace {
using Lock = std::unique_lock<std::mutex>;
struct Task {
    WorldGuard guard;
    std::function<void()> run;
    std::function<void(TaskOutcome)> done;
    bool serverObserver{};
};
template<class Request, class Receipt> struct Pending {
    Ticket ticket;
    WorldGuard guard;
    Request request;
    std::function<void(Receipt)> done;
};
using Capture = Pending<FrameCaptureRequest, FrameCaptureReceipt>;
using Render = Pending<RenderSample, RenderReceipt>;
struct Recording {
    Ticket ticket;
    std::function<void(AudioChunk)> chunk;
    std::function<void(AudioReceipt)> done;
    std::uint64_t frames{};
    std::size_t producing{};
};
struct State {
    std::uint64_t generation{1}, sequence{};
    std::string version{"fake"}, platform{"offline"}, locale{"en_US"};
    StoragePaths paths;
    std::int64_t steady{}, wall{};
    bool touch{}, resetting{};
    std::map<PreferenceFile, std::string> preferences;
    std::vector<std::string> logs, trace;
    std::map<std::string, Error> failures;
    std::vector<Error> mountFailures;
    std::optional<std::vector<ResourcePackEntry>> mounted;
    CapabilitySnapshot caps;
    SessionState session;
    std::shared_ptr<Events> events;
    PacketCaptureMode mode{PacketCaptureMode::Off};
    std::deque<Task> tasks;
    std::size_t maxTasks{64};
    fake::RecordingInputs inputs;
    std::set<std::pair<ColumnKey, std::int8_t>> residentSubChunks;
    std::map<std::tuple<int, int, int>, bool> blockEntities;
    std::optional<CameraPose> livePose;
    fake::ReplayState replay;
    fake::Actions actions;
    LaunchStatus launch;
    DimensionStatus dimension;
    BlockPickResult nextPick;
    bool codec{true}, presented{};
    InputAuthorityState input;
    SurfaceMetrics surface{1280, 720};
    std::optional<OfflineRenderSettings> offline;
    WorldGuard renderGuard;
    std::optional<double> clock;
    fake::RenderInputs render;
    std::deque<Capture> captures;
    std::deque<Render> renders;
    std::size_t maxCaptures{8};
    bool thumbnailEnabled{}, exportEnabled{}, closingRender{};
    std::optional<float> gain;
    std::shared_ptr<Recording> active;
    std::deque<std::shared_ptr<Recording>> recordings;
    bool deliveringAudio{};
    fake::HostState host;

    State() {
        session.guard.generation = generation;
        caps.gameVersion = version;
    }
    Ticket issue() { return {generation, ++sequence}; }
    Error error(ErrorCode code, std::string name, std::string reason) const {
        return makeError(code, version, std::move(name), std::move(reason));
    }
    std::optional<Error> check(char const* name, CapabilityState const* cap = nullptr,
                               std::optional<WorldGuard> guard = {}) {
        trace.emplace_back(name);
        if (resetting) return error(ErrorCode::Rejected, name, "reset in progress");
        if (guard && *guard != session.guard) return error(ErrorCode::StaleSession, name, "expired world guard");
        if (cap && !cap->available)
            return error(ErrorCode::Unavailable, cap->primitive.empty() ? name : cap->primitive,
                         cap->reason.empty() ? "capability unavailable" : cap->reason);
        if (auto failure = failures.extract(name)) return std::move(failure.mapped());
        return std::nullopt;
    }
    void markSubChunkResident(ColumnKey key, std::int8_t y) {
        residentSubChunks.emplace(key, y);
        inputs.columns[key].state.loaded = true;
    }
    void changeSession(SessionState next) {
        if (next.guard == WorldGuard{}) next.guard = session.guard;
        if (session.guard != next.guard) {
            replay.view = {};
            replay.observer.reset();
            replay.serverObserver.reset();
            replay.leases.clear();
            residentSubChunks.clear();
            blockEntities.clear();
            presented = false;
            nextPick = {};
        }
        session = std::move(next);
    }
    SurfaceMetrics metrics() const {
        if (offline && offline->width && offline->height)
            return {offline->width * offline->sampleCount, offline->height * offline->sampleCount, surface.dpiScale};
        return surface;
    }
};
} // namespace

struct Context : State {
    Context();
    std::unique_ptr<IPlatformHost> platformHost;
    std::mutex mutex;
    core::replay::EntityPoseSampler entityPoseSampler{};
    std::condition_variable idle;
    std::map<std::thread::id, std::size_t> depths;
    std::size_t inFlight{};

    // Callbacks may synchronously re-enter any primitive, including nested event delivery.
    template<class F> void dispatch(Lock& lock, F&& invoke) {
        auto it = depths.try_emplace(std::this_thread::get_id(), 0u).first;
        ++it->second;
        ++inFlight;
        lock.unlock();
        auto finish = [&] {
            lock.lock();
            if (!--it->second) depths.erase(it);
            --inFlight;
            idle.notify_all();
        };
        try { invoke(); }
        catch (...) { finish(); throw; }
        finish();
    }
    template<class Handler, class Arg> void emit(Lock& lock, Handler Events::* member, Arg const& arg, char const* name) {
        auto target = events;
        if (!target || !(target.get()->*member)) return;
        trace.emplace_back(name);
        dispatch(lock, [&] { (target.get()->*member)(arg); });
    }
};

namespace {
template<class T> T take(std::deque<T>& queue) {
    auto item = std::move(queue.front());
    queue.pop_front();
    return item;
}
void finishTask(Context& c, Lock& lock, TaskOutcome outcome) {
    auto task = take(c.tasks);
    if (outcome == TaskOutcome::Executed && task.guard != c.session.guard) outcome = TaskOutcome::Cancelled;
    c.dispatch(lock, [&] {
        if (outcome == TaskOutcome::Executed) task.run();
        if (task.done) task.done(outcome);
    });
}
Ticket enqueue(Context& c, Lock& lock, Task task) {
    auto ticket = c.issue();
    c.tasks.push_back(std::move(task));
    while (c.tasks.size() > c.maxTasks) finishTask(c, lock, TaskOutcome::Evicted);
    return ticket;
}
void refresh(Context& c, Lock& lock) {
    ++c.caps.revision;
    auto snapshot = c.caps;
    c.emit(lock, &Events::capabilitiesChanged, snapshot, "capabilitiesChanged");
}

std::optional<ActorState> actor(Context& c, ActorKey key, ActorDetail detail) {
    auto matches = [&](ActorState const& a) {
        return a.dimensionId == c.session.guard.dimensionId && (!key.uniqueId || a.uniqueId == key.uniqueId)
            && (!key.runtimeId || a.runtimeId == key.runtimeId);
    };
    std::optional<ActorState> result;
    if (c.inputs.localActor && matches(*c.inputs.localActor)) result = c.inputs.localActor;
    else if (key.uniqueId || key.runtimeId) {
        auto it = std::ranges::find_if(c.inputs.actors, matches);
        if (it != c.inputs.actors.end()) result = *it;
    }
    if (result && detail == ActorDetail::Pose) result->spawnPacket.reset();
    return result;
}

void finishFrame(Context& c, Lock& lock, Capture capture, ErrorCode code) {
    auto const& r = capture.request;
    auto metrics = c.metrics();
    FrameCaptureReceipt receipt{capture.ticket, r.frameIndex, r.ptsNumerator, r.ptsDenominator,
                                r.targetWidth ? r.targetWidth : metrics.width,
                                r.targetHeight ? r.targetHeight : metrics.height, r.alphaKey.has_value(), {}, c.render.captureError};
    if (code == ErrorCode::None && capture.guard != c.session.guard) code = ErrorCode::StaleSession;
    if (code != ErrorCode::None) receipt.error = c.error(code, "requestFrameCapture", "frame not delivered");
    if (receipt.error.code == ErrorCode::None) {
        auto pixels = std::uint64_t(receipt.width) * receipt.height;
        if (!pixels || pixels > receipt.rgbaBytes.max_size() / 4 || (!c.render.rgba.empty() && c.render.rgba.size() != pixels * 4))
            receipt.error = c.error(ErrorCode::InvalidArgument, "requestFrameCapture", "invalid frame size");
        else try {
            if (c.render.rgba.empty()) receipt.rgbaBytes.resize(pixels * 4);
            else receipt.rgbaBytes = c.render.rgba;
        } catch (std::bad_alloc const&) {
            receipt.error = c.error(ErrorCode::Failed, "requestFrameCapture", "allocation failed");
        }
    }
    c.dispatch(lock, [&] { capture.done(std::move(receipt)); });
}
void finishRender(Context& c, Lock& lock, ErrorCode code) {
    auto pending = take(c.renders);
    auto const& r = c.render;
    RenderReceipt receipt{pending.ticket, pending.request.frameIndex, r.clockApplied, r.sceneSubmitted, r.uiStable,
                          r.renderSizeChanged, c.metrics(), r.chunks, r.renderError};
    if (code == ErrorCode::None && pending.guard != c.session.guard) code = ErrorCode::StaleSession;
    if (code != ErrorCode::None) receipt.error = c.error(code, "renderSample", "sample not rendered");
    if (pending.request.capture) {
        auto it = std::ranges::find(c.captures, *pending.request.capture, &Capture::ticket);
        if (it != c.captures.end()) {
            auto capture = std::move(*it);
            c.captures.erase(it);
            finishFrame(c, lock, std::move(capture), receipt.error.code);
        }
    }
    c.dispatch(lock, [&] { pending.done(std::move(receipt)); });
}
void closeRender(Context& c, Lock& lock, bool all) {
    c.closingRender = true;
    while (!c.renders.empty()) finishRender(c, lock, ErrorCode::Cancelled);
    for (;;) {
        auto it = std::ranges::find_if(c.captures, [all](auto const& p) { return all || p.request.purpose == CapturePurpose::Export; });
        if (it == c.captures.end()) break;
        auto capture = std::move(*it);
        c.captures.erase(it);
        finishFrame(c, lock, std::move(capture), ErrorCode::Cancelled);
    }
    c.offline.reset();
    c.clock.reset();
    c.closingRender = false;
}

bool finishAudio(Context& c, Lock& lock, TaskOutcome outcome) {
    if (c.deliveringAudio || c.recordings.empty() || c.recordings.front()->producing) return false;
    auto recording = take(c.recordings);
    if (c.active == recording) c.active.reset();
    AudioReceipt receipt{recording->ticket, outcome, recording->frames, {}};
    if (outcome != TaskOutcome::Executed) {
        auto code = ErrorCode::Cancelled;
        if (outcome == TaskOutcome::Evicted) code = ErrorCode::Evicted;
        if (outcome == TaskOutcome::Rejected) code = ErrorCode::Rejected;
        receipt.error = c.error(code, "startCapture", "capture terminated");
    }
    c.deliveringAudio = true;
    try { c.dispatch(lock, [&] { recording->done(std::move(receipt)); }); }
    catch (...) { c.deliveringAudio = false; throw; }
    c.deliveringAudio = false;
    return true;
}

class FakeSystemCap final : public ISystemCap {
    Context& c;

public:
    explicit FakeSystemCap(Context& context) noexcept : c(context) {}

    Result<StoragePaths> storagePaths() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        return c.paths;
    }
    std::int64_t steadyNowNs() override { Lock lock(c.mutex); return c.steady; }
    std::int64_t wallNowMs() override { Lock lock(c.mutex); return c.wall; }
    void log(LogLevel, std::string_view message) override { Lock lock(c.mutex); c.logs.emplace_back(message); }
    std::string gameVersion() override { Lock lock(c.mutex); return c.version; }
    std::int32_t protocolVersion() override { Lock lock(c.mutex); return c.inputs.protocolVersion; }
    std::string platformName() override { Lock lock(c.mutex); return c.platform; }
    std::string activeLocale() override { Lock lock(c.mutex); return c.locale; }
    bool isTouchPrimary() override { Lock lock(c.mutex); return c.touch; }
    Result<std::optional<std::string>> readPreference(PreferenceFile file) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        auto it = c.preferences.find(file);
        return it == c.preferences.end() ? std::nullopt : std::optional{it->second};
    }
    Status writePreference(PreferenceFile file, std::string_view utf8) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        c.preferences[file] = utf8;
        return okStatus();
    }
    Result<std::vector<ResourcePackEntry>> activeResourcePacks() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.resourcePacks)) return *e;
        return c.mounted ? *c.mounted : c.inputs.packs;
    }
    Result<ResourcePackMountReport> mountResourcePacks(std::span<ResourcePackEntry const> packs) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.resourcePacks)) return *e;
        ResourcePackMountReport report{c.mountFailures.empty(), {}, c.mountFailures};
        if (report.allMounted) {
            c.mounted.emplace(packs.begin(), packs.end());
            for (auto const& p : packs) report.mountedIds.push_back(p.uuid);
            refresh(c, lock);
        }
        return report;
    }
    Status unmountResourcePacks() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        c.mounted.reset();
        refresh(c, lock);
        return okStatus();
    }
};

class FakeClientSessionCap final : public IClientSessionCap {
    Context& c;

public:
    explicit FakeClientSessionCap(Context& context) noexcept : c(context) {}

    Status setSimulationMode(SimulationMode const& mode) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, mode.exportTimeline ? &c.caps.exportClock : nullptr)) return *e;
        if (!std::isfinite(mode.timeScale) || mode.timeScale <= 0 || (!mode.gateClientTicks && mode.grantTick))
            return c.error(ErrorCode::InvalidArgument, __func__, "invalid simulation mode");
        c.replay.simulation = mode;
        return okStatus();
    }
    Result<Ticket> postToGameThread(WorldGuard g, std::function<void()> task, std::function<void(TaskOutcome)> done) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.clientTick, g)) return *e;
        if (!task) return c.error(ErrorCode::InvalidArgument, __func__, "missing task");
        return enqueue(c, lock, {g, std::move(task), std::move(done)});
    }
    CapabilityBits capabilityBits() noexcept override {
        Lock lock(c.mutex);
        return capabilityBitsOf(c.caps);
    }
    CapabilitySnapshot capabilities() override { Lock lock(c.mutex); return c.caps; }
    SessionState sessionState() override { Lock lock(c.mutex); return c.session; }
    bool popTopScreenIfExpected(std::span<std::string_view const> names) override {
        Lock lock(c.mutex);
        if (c.check(__func__) || c.session.screenName.empty()) return false;
        if (std::find(names.begin(), names.end(), c.session.screenName) == names.end()) return false;
        c.session.screenName.clear();
        c.session.screenOpen = false;
        return true;
    }
};

class FakeWorldSessionCap final : public IWorldSessionCap {
    Context& c;

public:
    explicit FakeWorldSessionCap(Context& context) noexcept : c(context) {}

    Result<bool> isWorldReady(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, nullptr, g)) return *e;
        return c.session.worldReady;
    }
    Result<DimensionProfile> readDimensionProfile(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.worldSnapshot, g)) return *e;
        if (auto it = c.inputs.profiles.find(g.dimensionId); it != c.inputs.profiles.end()) return it->second;
        DimensionProfile profile;
        profile.dimensionId = g.dimensionId;
        return profile;
    }
    Result<std::optional<std::string>> readDimensionDefinitions(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.readDimensionDefinitions, g)) return *e;
        return c.inputs.dimensionDefinitions;
    }
    Status installDimensionDefinition(WorldGuard g, DimensionProfile const& profile) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.installDimensionDefinition, g)) return *e;
        c.replay.installed.push_back(profile);
        c.inputs.profiles[profile.dimensionId] = profile;
        return okStatus();
    }
    Status registerDimension(WorldGuard g, DimensionProfile const& profile) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.registerDimension, g)) return *e;
        c.replay.registered.push_back(profile);
        c.inputs.profiles[profile.dimensionId] = profile;
        return okStatus();
    }
    Status prepareReplayLaunchConfig(LaunchConfigPayloads const& payloads) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        c.replay.launchConfig = payloads;
        c.replay.launchConfigCleared = false;
        return okStatus();
    }
    Status clearReplayLaunchConfig() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        c.replay.launchConfigCleared = true;
        ++c.replay.launchConfigClearCount;
        return okStatus();
    }
    Status launchReplayWorld(LaunchWorldRequest const& request) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.worldLaunch)) return *e;
        if (request.usePersistentChunks && (!c.codec || !c.caps.persistentChunks.available))
            return c.error(ErrorCode::Unavailable, __func__, "persistent chunks unavailable");
        c.replay.launchRequest = request;
        c.launch = {NativeProgress::Pending, request.levelId, {}};
        c.session.leaveDone = false;
        return okStatus();
    }
    Status cancelPendingReplayLaunch(std::string_view levelId) override {
        Lock lock(c.mutex);
        c.replay.cancelledLaunchIds.emplace_back(levelId);
        if (auto e = c.check(__func__)) return *e;
        if (levelId.empty() || c.launch.levelId != levelId || c.launch.progress != NativeProgress::Pending)
            return okStatus();
        c.launch = {};
        if (c.replay.launchRequest && c.replay.launchRequest->levelId == levelId) c.replay.launchRequest.reset();
        if (!c.session.inWorld && !c.session.inServer) c.session.leaveDone = true;
        return okStatus();
    }
    Result<LaunchStatus> launchStatus() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        return c.launch;
    }
    Status leaveReplayWorld(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, nullptr, g)) return *e;
        SessionState next;
        next.guard = {g.generation, g.sessionId + 1, 0};
        next.leaveDone = true;
        next.clientAvailable = c.session.clientAvailable;
        c.changeSession(std::move(next));
        c.launch = {};
        c.dimension = {};
        return okStatus();
    }
    Status changeDimension(WorldGuard g, DimensionChangeRequest const& request) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.dimensionChange, g)) return *e;
        c.replay.dimensionRequest = request;
        c.dimension = {NativeProgress::Pending, g.sessionId, request.targetDimensionId, false, {}};
        return okStatus();
    }
    Result<DimensionStatus> dimensionStatus() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        return c.dimension;
    }
    Status deleteReplayWorld(std::string_view levelId) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.worldLaunch)) return *e;
        if (levelId.empty()) return c.error(ErrorCode::InvalidArgument, __func__, "missing level id");
        if (c.session.inWorld && c.session.levelId == levelId) return c.error(ErrorCode::Busy, __func__, "active level");
        c.replay.deletedLevels.emplace_back(levelId);
        return okStatus();
    }
    Status retryDimensionChangeAck(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.dimensionChange, g)) return *e;
        c.dimension.waitingForAck = c.session.waitingForDimensionAck = false;
        return okStatus();
    }
};

class FakeClientPacketCap final : public IClientPacketCap {
    Context& c;

public:
    explicit FakeClientPacketCap(Context& context) noexcept : c(context) {}

    Status installEvents(Events events) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        if (!events.tick && !events.update && !events.packet && !events.sessionChanged && !events.capabilitiesChanged
            && !events.dimensionPending && !events.localViewSample && !events.memorySound)
            return c.error(ErrorCode::InvalidArgument, __func__, "missing events");
        if (c.events) return c.error(ErrorCode::Busy, __func__, "events already installed");
        c.events = std::make_shared<Events>(std::move(events));
        return okStatus();
    }
    Status uninstallEvents() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        if (c.depths.contains(std::this_thread::get_id())) return c.error(ErrorCode::WrongThread, __func__, "inside callback");
        auto detached = std::move(c.events);
        c.mode = PacketCaptureMode::Off;
        while (!c.tasks.empty()) finishTask(c, lock, TaskOutcome::Shutdown);
        if (c.inFlight) {
            auto error = c.error(ErrorCode::Busy, __func__, "callbacks active");
            lock.unlock();
            return error;
        }
        c.replay.simulation = {};
        c.replay.view = {};
        c.presented = false;
        c.replay.leases.clear();
        lock.unlock();
        return okStatus();
    }
    Status setPacketCaptureMode(PacketCaptureMode mode) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, mode == PacketCaptureMode::Off ? nullptr : &c.caps.packetCapture)) return *e;
        c.mode = mode;
        return okStatus();
    }
    LocalPlayerRemapResult remapLocalPlayerPacket(
        std::uint16_t id, std::string_view payload, LocalPlayerRemapSpec const& spec,
        std::optional<std::uint32_t> mode
    ) override {
        namespace P = core::protocol::PacketIds;
        using Status = LocalPlayerRemapStatus;
        auto toGameStatus = [](core::protocol::LocalPlayerRemapStatus s) {
            using S = core::protocol::LocalPlayerRemapStatus;
            switch (s) {
            case S::NotApplicable: return Status::NotApplicable;
            case S::SourceUnresolved: return Status::SourceUnresolved;
            case S::NotMatched: return Status::NotMatched;
            case S::Remapped: return Status::Remapped;
            case S::Unsupported: return Status::Unsupported;
            case S::Failed: return Status::Failed;
            }
            return Status::Failed;
        };
        Lock lock(c.mutex);
        auto handler = c.inputs.nativeRemap;
        lock.unlock(); // A test handler may call back into the context.
        if (handler) {
            core::protocol::LocalPlayerRemapSpec const protoSpec{
                spec.sourceUniqueId,
                spec.sourceRuntimeId,
                spec.sourceUuid,
                spec.targetUniqueId,
                spec.targetRuntimeId,
                spec.targetUuid,
            };
            auto result = handler(id, payload, protoSpec, mode);
            return {toGameStatus(result.status), std::move(result.payload)};
        }

        // Only the recording fixtures below are supported. Complex native packets require a handler.
        core::format::ByteBuffer in(payload), out;
        if (id == P::PlayerSkin) {
            if (payload.size() <= 16) return {Status::Failed, {}};
            if (!spec.sourceUuid) return {Status::SourceUnresolved, {}};
            if (std::memcmp(payload.data(), spec.sourceUuid->data(), 16) != 0) return {Status::NotMatched, {}};
            out.write(spec.targetUuid.data(), 16);
            in.mReadPointer = 16;
        } else if (id == P::PlayerList) {
            std::vector<core::protocol::PlayerListEntrySummary> entries;
            if (!core::protocol::parsePlayerListEntries(payload, entries)) return {Status::Failed, {}};
            if (entries.size() != 1) return {Status::Unsupported, {}};
            auto const& entry = entries.front();
            if (entry.isRemove && !spec.sourceUuid) return {Status::SourceUnresolved, {}};
            if (entry.uuid != spec.sourceUuid && (entry.isRemove || entry.uniqueId != spec.sourceUniqueId))
                return {Status::NotMatched, {}};
            bool const flat = entry.isRemove ? payload.size() == 18 : payload.front() == 0;
            if (flat) ++in.mReadPointer;
            auto count = in.getUnsignedVarInt();
            if (!count || count.value() != 1) return {Status::Unsupported, {}};
            if (!flat) in.mReadPointer += 2;
            out.write(payload.data(), in.mReadPointer);
            out.write(spec.targetUuid.data(), 16);
            in.mReadPointer += 16;
            if (!entry.isRemove) {
                if (!in.getVarInt64()) return {Status::Failed, {}};
                out.writeVarInt64(spec.targetUniqueId);
            }
        } else if (id == P::StartGame) {
            auto start = core::protocol::parseStartGameIdentity(payload);
            if (!start || !in.getVarInt64() || !in.getUnsignedVarInt64()) return {Status::Failed, {}};
            bool const unique = start->entityUniqueId == spec.sourceUniqueId;
            bool const runtime = start->runtimeId == spec.sourceRuntimeId;
            if (!unique && !runtime) return {Status::NotMatched, {}};
            out.writeVarInt64(unique ? spec.targetUniqueId : start->entityUniqueId);
            out.writeUnsignedVarInt64(runtime ? spec.targetRuntimeId : start->runtimeId);
        } else if (id == P::AddPlayer) {
            auto header = core::protocol::parseAddPlayerHeader(payload);
            if (!header) return {Status::Failed, {}};
            // WorldCapture uses encodeMinimalAddPlayer for remote actors with no links.
            in.mReadPointer = 16;
            if (!in.getString(256) || !in.getUnsignedVarInt64() || !in.getString(256)) return {Status::Failed, {}};
            in.mReadPointer += 9 * sizeof(float) + 8; // pose, velocity and empty held item
            auto type = in.getVarInt();
            if (!type) return {Status::Failed, {}};
            in.mReadPointer += 3; // empty metadata and property lists
            auto unique = in.getUnsignedInt64();
            if (!unique) return {Status::Failed, {}};
            core::protocol::MinimalAddPlayerSpec player{
                header->uuid, header->name, header->runtimeId, static_cast<int64_t>(unique.value()),
                header->x, header->y, header->z, header->pitch, header->yaw, header->headYaw, type.value()
            };
            if (core::protocol::encodeMinimalAddPlayer(player) != payload) return {Status::Unsupported, {}};
            if (player.uuid != spec.sourceUuid && player.runtimeId != spec.sourceRuntimeId && player.uniqueId != spec.sourceUniqueId)
                return {Status::NotMatched, {}};
            player.uuid = spec.targetUuid;
            player.runtimeId = spec.targetRuntimeId;
            player.uniqueId = spec.targetUniqueId;
            return {Status::Remapped, core::protocol::encodeMinimalAddPlayer(player)};
        } else {
            return {Status::Unsupported, {}};
        }
        out.mBuffer.append(payload.substr(in.mReadPointer));
        return {Status::Remapped, std::move(out.mBuffer)};
    }
};

class FakeWorldPacketCap final : public IWorldPacketCap {
    Context& c;

public:
    explicit FakeWorldPacketCap(Context& context) noexcept : c(context) {}

    void setReplayDefaultGameType(std::int32_t gameType) noexcept override {
        Lock lock(c.mutex);
        c.replay.replayDefaultGameType = gameType;
    }
    Status applyPacket(WorldGuard g, std::uint16_t id, std::string_view payload) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.packetReplay, g)) return *e;
        c.actions.packets.push_back({id, std::string(payload), g});
        if (id == core::protocol::PacketIds::SubChunkPacket) {
            std::vector<core::protocol::SubChunkEntryData> entries;
            if (core::protocol::parseSubChunkPacketEntries(payload, entries)) {
                for (auto const& entry : entries) {
                    if (entry.result != 1 && entry.result != 6) continue;
                    auto const& coord = entry.coord;
                    if (coord.dimension != g.dimensionId || !std::in_range<std::int8_t>(coord.y)) continue;
                    c.markSubChunkResident({coord.x, coord.z}, static_cast<std::int8_t>(coord.y));
                }
            }
        } else if (id == core::protocol::PacketIds::FullChunkData) {
            auto const packet = core::protocol::parseLevelChunkPacket(payload);
            if (packet && packet->dimensionId == g.dimensionId)
                c.inputs.columns[{packet->chunkX, packet->chunkZ}].state.loaded = true;
        }
        return okStatus();
    }
};

class FakeActorAccessCap final : public IActorAccessCap {
    Context& c;

public:
    explicit FakeActorAccessCap(Context& context) noexcept : c(context) {}

    void setEntityPoseSampler(core::replay::EntityPoseSampler sampler) noexcept override {
        Lock lock(c.mutex);
        c.entityPoseSampler = sampler;
    }
    Result<world::ActorCaptureBatch> captureActorStates(WorldGuard g, world::ActorCaptureOptions const& options) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.worldSnapshot, g)) return *e;
        if (auto e = c.check("enumerateActors", &c.caps.worldSnapshot, g)) return *e;
        world::ActorCaptureBatch out;
        std::set<std::pair<std::int64_t, std::uint64_t>> known;
        std::set<std::int64_t>  seenUniqueIds;
        std::set<std::uint64_t> seenRuntimeIds;
        for (auto key : options.knownActors) known.emplace(key.uniqueId, key.runtimeId);
        auto const exclude = options.excludeActor;
        auto add = [&](ActorState const& a) -> std::optional<Error> {
            if (a.dimensionId != g.dimensionId) return {};
            if ((exclude.uniqueId || exclude.runtimeId)
                && (a.uniqueId == exclude.uniqueId || a.runtimeId == exclude.runtimeId)) return {};
            if (seenUniqueIds.contains(a.uniqueId) || seenRuntimeIds.contains(a.runtimeId)) return {};
            seenUniqueIds.insert(a.uniqueId);
            seenRuntimeIds.insert(a.runtimeId);
            if (auto e = c.check("readActorState", &c.caps.worldSnapshot, g)) return e;
            auto& state = out.actors.emplace_back(a);
            if (known.contains({a.uniqueId, a.runtimeId}) || options.unknownDetail == ActorDetail::Pose)
                state.spawnPacket.reset();
            return {};
        };
        if (c.inputs.localActor) {
            if (auto e = add(*c.inputs.localActor)) return *e;
        }
        for (auto const& a : c.inputs.actors) {
            if (auto e = add(a)) return *e;
        }
        if (options.includeLocalActor) {
            if (auto e = c.check("readLocalActor", &c.caps.worldSnapshot, g)) return *e;
            out.localActor = actor(c, {c.session.localActorId, c.session.localRuntimeId}, options.localDetail);
        }
        return out;
    }
    Result<std::optional<ActorState>> readLocalActor(WorldGuard g, ActorDetail detail) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.worldSnapshot, g)) return *e;
        return actor(c, {c.session.localActorId, c.session.localRuntimeId}, detail);
    }
    Result<std::vector<ActorKey>> enumerateActors(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.worldSnapshot, g)) return *e;
        std::vector<ActorKey> keys;
        std::set<std::int64_t> seen;
        auto add = [&](ActorState const& a) {
            if (a.dimensionId == g.dimensionId && seen.insert(a.uniqueId).second) keys.push_back({a.uniqueId, a.runtimeId});
        };
        if (c.inputs.localActor) add(*c.inputs.localActor);
        for (auto const& a : c.inputs.actors) add(a);
        return keys;
    }
    Result<std::optional<ActorState>> readActorState(WorldGuard g, ActorKey key, ActorDetail detail) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.worldSnapshot, g)) return *e;
        return actor(c, key, detail);
    }
    Result<std::vector<Packet>> readInventoryAndHud(WorldGuard g, ActorKey key) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.inventoryAndHud, g)) return *e;
        auto it = c.inputs.inventoryByRuntimeId.find(key.runtimeId);
        if (it == c.inputs.inventoryByRuntimeId.end()) return std::vector<Packet>{};
        return it->second;
    }
    Result<std::vector<Packet>> readLocalInventoryAndHud(WorldGuard guard, ActorKey key) override {
        return readInventoryAndHud(guard, key);
    }
    Result<std::string> serializeItemRegistry(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.serializeItemRegistry, g)) return *e;
        return c.inputs.itemRegistry;
    }
    Status applyEntityMoveSample(WorldGuard g, core::format::EntityMoveSample const& move) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.entityInterpolation, g)) return *e;
        c.actions.moves.push_back(move);
        auto update = [&](ActorState& a) {
            if (a.dimensionId != g.dimensionId || a.uniqueId != move.actorUniqueId) return;
            a.position = {move.x, move.y, move.z};
            a.yaw = move.yaw;
            a.pitch = move.pitch;
            a.headYaw = move.headYaw;
            a.bodyYaw = move.bodyYaw;
            a.onGround = move.onGround;
        };
        if (c.inputs.localActor) update(*c.inputs.localActor);
        for (auto& a : c.inputs.actors) update(a);
        return okStatus();
    }
    Status resetEntityInterpolation(WorldGuard g, std::uint64_t id) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.entityInterpolation, g)) return *e;
        c.actions.interpolationResets.push_back(id);
        return okStatus();
    }
    Status finishReplayActorTick(WorldGuard g, bool /*bulkCatchUp*/) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.clientTick, g)) return *e;
        return okStatus();
    }
    Status holdItemUseBetweenTicks(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.clientTick, g)) return *e;
        return okStatus();
    }
};

class FakeTerrainAccessCap final : public ITerrainAccessCap {
    Context& c;

public:
    explicit FakeTerrainAccessCap(Context& context) noexcept : c(context) {}

    std::optional<bool> hasBlockEntity(WorldGuard g, int x, int y, int z) override {
        Lock lock(c.mutex);
        if (c.check(__func__, nullptr, g)) return std::nullopt;
        auto const it = c.blockEntities.find({x, y, z});
        if (it == c.blockEntities.end()) return std::nullopt;
        return it->second;
    }

    std::optional<bool> hasPendingChunkLoads(WorldGuard) override { return std::nullopt; }
    std::optional<uint64_t> terrainRenderProgress() const noexcept override { return std::nullopt; }

    Result<WorldSample> sampleWorld(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, nullptr, g)) return *e;
        return c.inputs.world;
    }
    Result<BlockPickResult> pickBlock(WorldGuard g, Vec3 start, Vec3 end) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.blockRaycast, g)) return *e;
        c.actions.picks.emplace_back(start, end);
        return std::exchange(c.nextPick, {});
    }
    Result<std::vector<ColumnKey>> enumerateLoadedColumns(WorldGuard g, ColumnKey center, std::int32_t radius) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.worldSnapshot, g)) return *e;
        if (radius < 0) return c.error(ErrorCode::InvalidArgument, __func__, "negative radius");
        std::vector<ColumnKey> result;
        for (auto const& [key, column] : c.inputs.columns) {
            if (column.state.loaded && std::abs(std::int64_t(key.first) - center.first) <= radius
                && std::abs(std::int64_t(key.second) - center.second) <= radius) result.push_back(key);
        }
        return result;
    }
    Result<ColumnState> readColumnState(WorldGuard g, ColumnKey key) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.readColumnState, g)) return *e;
        auto it = c.inputs.columns.find(key);
        return it == c.inputs.columns.end() ? ColumnState{} : it->second.state;
    }
    Result<bool> isColumnReadyForInjection(WorldGuard g, ColumnKey key) override {
        auto state = readColumnState(g, key);
        if (auto e = errorOf(state)) return *e;
        return std::get<0>(state).ready();
    }
    SubChunkPresence readSubChunkPresence(WorldGuard g, ColumnKey key, std::int8_t y) override {
        Lock lock(c.mutex);
        if (c.check(__func__, &c.caps.readColumnState, g)) return {};
        auto it = c.inputs.columns.find(key);
        if (it == c.inputs.columns.end() || !it->second.state.loaded) return {SubChunkResidency::Missing, true};
        if (c.residentSubChunks.contains({key, y})) return {SubChunkResidency::Resident};
        return {};
    }
    Result<SerializedColumn> serializeColumn(WorldGuard g, ColumnKey key, bool persistent) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.worldSnapshot, g)) return *e;
        auto it = c.inputs.columns.find(key);
        if (it == c.inputs.columns.end() || !it->second.state.ready()) return c.error(ErrorCode::Unavailable, __func__, "column not ready");
        auto column = it->second.data;
        if (!persistent || !c.codec || !c.caps.persistentChunks.available) column.persistentChunk.clear();
        return column;
    }
    Status applyLevelChunk(WorldGuard g, std::string_view payload) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.chunkInjection, g)) return *e;
        c.actions.levelChunks.emplace_back(payload);
        return okStatus();
    }
    Status applySubChunk(WorldGuard g, std::string_view payload) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.chunkInjection, g)) return *e;
        c.actions.subChunks.emplace_back(payload);
        return okStatus();
    }
    Status notifySubChunkLoaded(WorldGuard g, ColumnKey key, std::int8_t y) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.chunkInjection, g)) return *e;
        c.actions.loaded.emplace_back(key, y);
        c.markSubChunkResident(key, y);
        return okStatus();
    }
    Status markChunkDirty(WorldGuard g, ColumnKey key) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.chunkInjection, g)) return *e;
        c.actions.dirty.push_back(key);
        return okStatus();
    }
    Result<ColumnLease> retainColumn(WorldGuard g, ColumnKey key) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.columnRetention, g)) return *e;
        ColumnLease lease{c.issue(), g, key};
        c.replay.leases.emplace(lease.id.sequence, lease);
        return lease;
    }
    Status releaseColumn(ColumnLease const& lease) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        if (lease.id.generation != c.generation || !lease.id.sequence || lease.id.sequence > c.sequence)
            return c.error(ErrorCode::InvalidArgument, __func__, "unknown lease");
        auto it = c.replay.leases.find(lease.id.sequence);
        if (it == c.replay.leases.end()) return okStatus();
        if (it->second.guard != lease.guard || it->second.key != lease.key)
            return c.error(ErrorCode::InvalidArgument, __func__, "lease mismatch");
        c.replay.leases.erase(it);
        return okStatus();
    }
};

class FakePersistentWorldCap final : public IPersistentWorldCap {
    Context& c;

public:
    explicit FakePersistentWorldCap(Context& context) noexcept : c(context) {}

    Result<PersistentUpdates> readPersistentUpdates(WorldGuard g, std::uint16_t id, std::string_view payload) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.packetCodec, g)) return *e;
        auto it = c.inputs.updatesByPacket.find({id, std::string(payload)});
        return it == c.inputs.updatesByPacket.end() ? c.inputs.persistentUpdates : it->second;
    }
    Result<PersistentBlockApplyOutcome> applyPersistentBlockUpdates(
        WorldGuard g, std::span<core::format::PersistentBlockUpdateEntry const> updates
    ) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.persistentBlocks, g)) return *e;
        c.actions.blocks.insert(c.actions.blocks.end(), updates.begin(), updates.end());
        PersistentBlockApplyOutcome outcome;
        outcome.applied = updates.size();
        return outcome;
    }
    Status applyPersistentItemUpdate(WorldGuard g, core::format::PersistentItemUpdateEntry const& update) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.persistentItems, g)) return *e;
        c.actions.items.push_back(update);
        return okStatus();
    }
};

class FakeCameraPresentationCap final : public ICameraPresentationCap {
    Context& c;

public:
    explicit FakeCameraPresentationCap(Context& context) noexcept : c(context) {}

    Status applyPresentation(WorldGuard g, Presentation const& presentation) override {
        Lock lock(c.mutex);
        auto const& cam = presentation.camera;
        if (auto e = c.check(__func__, cam.pose ? &c.caps.observerPose : nullptr, g)) return *e;
        if (cam.clearMode > ClearCameraMode::RestoreAndCancel)
            return c.error(ErrorCode::InvalidArgument, __func__, "invalid camera clear mode");
        c.replay.view = presentation;
        c.session.replayPreview = presentation.visibility.screenPreview;
        c.presented = true;
        if (cam.mode == CameraMode::NativeFree) {
            c.replay.lastClearCameraMode = cam.clearMode;
            c.replay.clearCameraModeHistory.push_back(cam.clearMode);
            if (cam.clearMode == ClearCameraMode::RestoreAndCancel) {
                // Detach all matching moves before any completion can re-enter the queue.
                std::vector<std::function<void(TaskOutcome)>> cancelled;
                for (auto it = c.tasks.begin(); it != c.tasks.end();) {
                    if (it->serverObserver && it->guard == g) {
                        cancelled.push_back(std::move(it->done));
                        it = c.tasks.erase(it);
                    } else ++it;
                }
                for (auto& done : cancelled) c.dispatch(lock, [&] { done(TaskOutcome::Cancelled); });
            }
        }
        return okStatus();
    }
    Result<PlayerPose> readPlayerPose(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, nullptr, g)) return *e;
        if (c.inputs.playerPose) return *c.inputs.playerPose;
        if (c.livePose) {
            auto const& p = *c.livePose;
            return PlayerPose{p.position.x, p.position.y, p.position.z, p.yaw, p.pitch, p.fov, p.valid};
        }
        if (c.inputs.localActor) {
            auto const& a = *c.inputs.localActor;
            return PlayerPose{a.position.x, a.position.y, a.position.z, a.yaw, a.pitch, 70.f, true, true, true, false, true, a.onGround};
        }
        return PlayerPose{};
    }
    Result<RenderedCamera> readRenderedCamera(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, nullptr, g)) return *e;
        if (c.inputs.camera) return *c.inputs.camera;
        if (c.livePose) return RenderedCamera{*c.livePose, {}, false, 0};
        return c.error(ErrorCode::Unavailable, __func__, "no rendered frame");
    }
    Result<float> readRenderedFov(WorldGuard g, std::uint64_t frameIndex) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, nullptr, g)) return *e;
        if (!c.inputs.camera && c.livePose && !frameIndex) return c.livePose->fov;
        if (!c.inputs.camera || frameIndex != c.inputs.camera->frameIndex)
            return c.error(ErrorCode::Unavailable, __func__, "frame unavailable");
        return c.inputs.camera->pose.fov;
    }
    Status setObserverFeet(WorldGuard g, core::model::Vec3 feet, float yaw, float pitch) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.observerPose, g)) return *e;
        c.replay.observer = CameraPose{feet, yaw, pitch, 0, 70, true};
        c.inputs.world.observerFeet = feet;
        return okStatus();
    }
    Result<Ticket> setServerObserverFeet(WorldGuard g, core::model::Vec3 feet, float yaw, float pitch, std::function<void(Status)> done) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.serverObserverFeet, g)) return *e;
        if (!done) return c.error(ErrorCode::InvalidArgument, __func__, "missing completion");
        auto run = [&c = c, g, feet, yaw, pitch] {
            Lock inner(c.mutex);
            if (c.session.guard == g) c.replay.serverObserver = CameraPose{feet, yaw, pitch, 0, 70, true};
        };
        auto finish = [done = std::move(done), version = c.version](TaskOutcome outcome) {
            if (outcome == TaskOutcome::Executed) return done(okStatus());
            auto code = outcome == TaskOutcome::Evicted ? ErrorCode::Evicted : ErrorCode::Cancelled;
            done(makeError(code, version, "setServerObserverFeet", "server move cancelled"));
        };
        return enqueue(c, lock, {g, std::move(run), std::move(finish), true});
    }
    Status resetMovementCorrection(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.observerPose, g)) return *e;
        return okStatus();
    }
    Status setInputAuthority(InputAuthorityState const& input) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        c.input = input;
        return okStatus();
    }
    Status clearParticles(WorldGuard g) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.hideParticles, g)) return *e;
        return okStatus();
    }
};

class FakeRenderCap final : public IRenderCap {
    Context& c;

public:
    explicit FakeRenderCap(Context& context) noexcept : c(context) {}

    Result<SurfaceMetrics> surfaceMetrics() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        return c.metrics();
    }
    Result<Ticket> requestFrameCapture(WorldGuard g, FrameCaptureRequest const& r, std::function<void(FrameCaptureReceipt)> done) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.frameCapture, g)) return *e;
        bool exporting = r.purpose == CapturePurpose::Export;
        if (!(exporting ? c.exportEnabled : c.thumbnailEnabled)) return c.error(ErrorCode::Unavailable, __func__, "capture disabled");
        if (!done || r.ptsDenominator <= 0 || bool(r.targetWidth) != bool(r.targetHeight) || r.targetWidth > 16384 || r.targetHeight > 16384)
            return c.error(ErrorCode::InvalidArgument, __func__, "invalid capture request");
        if (exporting && (!c.offline || c.renderGuard != g)) return c.error(ErrorCode::Unavailable, __func__, "offline render inactive");
        if (c.closingRender || (exporting && c.captures.size() >= c.offline->capacity)) return c.error(ErrorCode::Busy, __func__, "capture busy");
        auto ticket = c.issue();
        c.actions.captures.push_back(r);
        c.captures.push_back({ticket, g, r, std::move(done)});
        while (c.captures.size() > c.maxCaptures) finishFrame(c, lock, take(c.captures), ErrorCode::Evicted);
        return ticket;
    }
    Status beginOfflineRender(WorldGuard g, OfflineRenderSettings const& settings) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.offlineRender, g)) return *e;
        if (c.offline || c.closingRender) return c.error(ErrorCode::Busy, __func__, "offline render active");
        if (!settings.capacity || !settings.sampleCount || bool(settings.width) != bool(settings.height)
            || (!settings.width && settings.sampleCount != 1) || std::uint64_t(settings.width) * settings.sampleCount > 16384
            || std::uint64_t(settings.height) * settings.sampleCount > 16384)
            return c.error(ErrorCode::InvalidArgument, __func__, "invalid render settings");
        c.renderGuard = g;
        c.offline = settings;
        return okStatus();
    }
    Result<Ticket> renderSample(WorldGuard g, RenderSample const& s, std::function<void(RenderReceipt)> done) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.offlineRender, g)) return *e;
        if (!c.offline || g != c.renderGuard) return c.error(ErrorCode::Unavailable, __func__, "offline render inactive");
        if (c.closingRender || !c.renders.empty()) return c.error(ErrorCode::Busy, __func__, "render busy");
        if (!done || !s.replayTime.isValid() || !s.clientTime.isValid() || !std::isfinite(s.deltaTicks) || s.deltaTicks < 0
            || s.wholeTicks < 0 || bool(s.capture) != (s.pass == RenderPass::Capture))
            return c.error(ErrorCode::InvalidArgument, __func__, "invalid render sample");
        if (s.capture) {
            auto it = std::ranges::find(c.captures, *s.capture, &Capture::ticket);
            if (it == c.captures.end() || it->guard != g || it->request.frameIndex != s.frameIndex || it->request.purpose != CapturePurpose::Export)
                return c.error(ErrorCode::InvalidArgument, __func__, "capture mismatch");
        }
        auto ticket = c.issue();
        c.clock = static_cast<double>(s.clientTime.value());
        c.actions.renders.push_back(s);
        c.renders.push_back({ticket, g, s, std::move(done)});
        if (c.render.autoComplete) finishRender(c, lock, ErrorCode::None);
        return ticket;
    }
    Status endOfflineRender() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        if (c.closingRender) return c.error(ErrorCode::Busy, __func__, "already closing");
        closeRender(c, lock, false);
        return okStatus();
    }
    Status releaseRenderResources() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        if (c.closingRender) return c.error(ErrorCode::Busy, __func__, "already closing");
        closeRender(c, lock, true);
        return okStatus();
    }
};

class FakeAudioCap final : public IAudioCap {
    Context& c;

public:
    explicit FakeAudioCap(Context& context) noexcept : c(context) {}

    Status setListener(AudioListenerData const& listener) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, listener.valid ? &c.caps.nativeSpatialAudio : nullptr)) return *e;
        c.replay.listener = listener;
        return okStatus();
    }
    Status playMemorySound(MemorySoundPlayRequest const& sound) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.memoryAudio)) return *e;
        if (sound.bytes.empty() && !c.replay.memorySoundCache.contains(sound.contentHash))
            return c.error(ErrorCode::Unavailable, __func__, "uncached sound");
        if (!sound.bytes.empty()) c.replay.memorySoundCache[sound.contentHash] = sound.bytes;
        c.actions.sounds.push_back(sound);
        return okStatus();
    }
    Result<Ticket> startCapture(std::function<void(AudioChunk)> chunk, std::function<void(AudioReceipt)> done) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__, &c.caps.fmodCapture)) return *e;
        if (c.active) return c.error(ErrorCode::Busy, __func__, "capture active");
        if (!chunk || !done) return c.error(ErrorCode::InvalidArgument, __func__, "missing callback");
        auto ticket = c.issue();
        c.active = std::make_shared<Recording>(Recording{ticket, std::move(chunk), std::move(done)});
        c.recordings.push_back(c.active);
        return ticket;
    }
    Status stopCapture() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        c.active.reset();
        return okStatus();
    }
    Status setMasterGain(std::optional<float> gain) override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        if (gain && (!std::isfinite(*gain) || *gain < 0)) return c.error(ErrorCode::InvalidArgument, __func__, "invalid gain");
        c.gain = gain;
        return okStatus();
    }
    Status drainReceipts() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        if (c.deliveringAudio) return c.error(ErrorCode::Busy, __func__, "receipt in progress");
        while (!c.recordings.empty()) {
            if (c.active || !finishAudio(c, lock, TaskOutcome::Executed)) return c.error(ErrorCode::Busy, __func__, "capture active");
        }
        return okStatus();
    }
    Status releaseAudioResources() override {
        Lock lock(c.mutex);
        if (auto e = c.check(__func__)) return *e;
        if (c.deliveringAudio || !c.recordings.empty()) return c.error(ErrorCode::Busy, __func__, "pending audio receipts");
        c.gain.reset();
        c.replay.listener = {};
        c.replay.memorySoundCache.clear();
        return okStatus();
    }
};

class FakePlatformHost final : public game::IPlatformHost {
    Context& mContext;
    FakeSystemCap mSystemCap{mContext};
    FakeClientSessionCap mClientSessionCap{mContext};
    FakeWorldSessionCap mWorldSessionCap{mContext};
    FakeClientPacketCap mClientPacketCap{mContext};
    FakeWorldPacketCap mWorldPacketCap{mContext};
    FakeActorAccessCap mActorAccessCap{mContext};
    FakeTerrainAccessCap mTerrainAccessCap{mContext};
    FakePersistentWorldCap mPersistentWorldCap{mContext};
    FakeCameraPresentationCap mCameraPresentationCap{mContext};
    FakeRenderCap mRenderCap{mContext};
    FakeAudioCap mAudioCap{mContext};

public:
    explicit FakePlatformHost(Context& context) noexcept : mContext(context) {}

    Context& context() noexcept override { return mContext; }
    Context const& context() const noexcept override { return mContext; }
    ISystemCap& system() noexcept override { return mSystemCap; }
    IClientSessionCap& clientSession() noexcept override { return mClientSessionCap; }
    IWorldSessionCap& worldSession() noexcept override { return mWorldSessionCap; }
    IClientPacketCap& clientPackets() noexcept override { return mClientPacketCap; }
    IWorldPacketCap& worldPackets() noexcept override { return mWorldPacketCap; }
    IActorAccessCap& actors() noexcept override { return mActorAccessCap; }
    ITerrainAccessCap& terrain() noexcept override { return mTerrainAccessCap; }
    IPersistentWorldCap& persistentWorld() noexcept override { return mPersistentWorldCap; }
    ICameraPresentationCap& camera() noexcept override { return mCameraPresentationCap; }
    IRenderCap& render() noexcept override { return mRenderCap; }
    IAudioCap& audio() noexcept override { return mAudioCap; }
};
} // namespace

Context::Context() : platformHost(std::make_unique<FakePlatformHost>(*this)) {}

IPlatformHost& host(Context& c) noexcept { return *c.platformHost; }
ISystemCap& systemCap(Context& c) noexcept { return host(c).system(); }
IClientSessionCap& clientSessionCap(Context& c) noexcept { return host(c).clientSession(); }
IWorldSessionCap& worldSessionCap(Context& c) noexcept { return host(c).worldSession(); }
IClientPacketCap& clientPacketCap(Context& c) noexcept { return host(c).clientPackets(); }
IWorldPacketCap& worldPacketCap(Context& c) noexcept { return host(c).worldPackets(); }
IActorAccessCap& actorAccessCap(Context& c) noexcept { return host(c).actors(); }
ITerrainAccessCap& terrainAccessCap(Context& c) noexcept { return host(c).terrain(); }
IPersistentWorldCap& persistentWorldCap(Context& c) noexcept { return host(c).persistentWorld(); }
ICameraPresentationCap& cameraPresentationCap(Context& c) noexcept { return host(c).camera(); }
IRenderCap& renderCap(Context& c) noexcept { return host(c).render(); }
IAudioCap& audioCap(Context& c) noexcept { return host(c).audio(); }

Context& activeContext() {
    static Context context;
    return context;
}
Context* createContext() {
    try { return new Context; }
    catch (std::bad_alloc const&) { return nullptr; }
}
namespace {
bool tryReset(Context& c) {
    Lock lock(c.mutex);
    if (c.resetting || c.depths.contains(std::this_thread::get_id())) return false;
    c.resetting = true;
    auto detached = std::move(c.events);
    c.active.reset();
    c.idle.wait(lock, [&] { return !c.inFlight; });
    while (!c.tasks.empty()) finishTask(c, lock, TaskOutcome::Shutdown);
    closeRender(c, lock, true);
    while (finishAudio(c, lock, TaskOutcome::Shutdown)) {}
    auto generation = c.generation + 1;
    static_cast<State&>(c) = State{};
    c.session.guard.generation = c.generation = generation;
    lock.unlock();
    return true;
}
} // namespace
void destroyContext(Context* c) {
    if (!c || c == &activeContext()) return;
    if (!tryReset(*c)) return;
    delete c;
}

namespace fake {
core::protocol::NativeLocalPlayerRemapFn nativeRemap(Context& ctx) {
    return [&ctx](auto id, auto payload, auto const& spec, auto mode) -> core::protocol::LocalPlayerRemapResult {
        LocalPlayerRemapSpec const gameSpec{
            spec.sourceUniqueId,
            spec.sourceRuntimeId,
            spec.sourceUuid,
            spec.targetUniqueId,
            spec.targetRuntimeId,
            spec.targetUuid,
        };
        auto result = client::remapLocalPlayerPacket(ctx, id, payload, gameSpec, mode);
        auto toProtocolStatus = [](LocalPlayerRemapStatus s) {
            using S = LocalPlayerRemapStatus;
            switch (s) {
            case S::NotApplicable: return core::protocol::LocalPlayerRemapStatus::NotApplicable;
            case S::SourceUnresolved: return core::protocol::LocalPlayerRemapStatus::SourceUnresolved;
            case S::NotMatched: return core::protocol::LocalPlayerRemapStatus::NotMatched;
            case S::Remapped: return core::protocol::LocalPlayerRemapStatus::Remapped;
            case S::Unsupported: return core::protocol::LocalPlayerRemapStatus::Unsupported;
            case S::Failed: return core::protocol::LocalPlayerRemapStatus::Failed;
            }
            return core::protocol::LocalPlayerRemapStatus::Failed;
        };
        return {toProtocolStatus(result.status), std::move(result.payload)};
    };
}
ScopedFakeContext::ScopedFakeContext() {
    if (!ctx) throw std::bad_alloc();
}
void reset(Context& c) {
    (void)tryReset(c);
}
void setGameVersion(Context& c, std::string value) {
    Lock lock(c.mutex);
    c.version = std::move(value);
    c.caps.gameVersion = c.version;
}
void setPlatformName(Context& c, std::string value) { Lock lock(c.mutex); c.platform = std::move(value); }
void setStoragePaths(Context& c, StoragePaths value) { Lock lock(c.mutex); c.paths = std::move(value); }
void setSteadyNowNs(Context& c, std::int64_t value) { Lock lock(c.mutex); c.steady = value; }
void setWallNowMs(Context& c, std::int64_t value) { Lock lock(c.mutex); c.wall = value; }
void setTouchPrimary(Context& c, bool value) { Lock lock(c.mutex); c.touch = value; }
void setLocale(Context& c, std::string value) { Lock lock(c.mutex); c.locale = std::move(value); }
void setCapabilities(Context& c, CapabilitySnapshot caps) {
    Lock lock(c.mutex);
    if (caps.gameVersion.empty()) caps.gameVersion = c.version;
    c.caps = std::move(caps);
    c.thumbnailEnabled = c.exportEnabled = c.caps.frameCapture.available;
}
void setAllCapabilitiesAvailable(Context& c, bool enabled, std::string reason) {
    Lock lock(c.mutex);
    if (!enabled && reason.empty()) reason = "disabled";
    auto& caps = c.caps;
    caps.gameVersion = c.version;
    ++caps.revision;
    auto set = [&](CapabilityState& cap, char const* name) { cap = {enabled, c.version, name, reason}; };
    set(caps.clientTick, "clientTick");
    set(caps.packetCapture, "packetCapture");
    set(caps.packetCodec, "packetCodec");
    set(caps.packetReplay, "packetReplay");
    set(caps.worldLaunch, "worldLaunch");
    set(caps.dimensionChange, "dimensionChange");
    set(caps.worldSnapshot, "worldSnapshot");
    set(caps.chunkInjection, "chunkInjection");
    set(caps.readColumnState, "readColumnState");
    set(caps.serializeItemRegistry, "serializeItemRegistry");
    set(caps.installDimensionDefinition, "installDimensionDefinition");
    set(caps.registerDimension, "registerDimension");
    set(caps.readDimensionDefinitions, "readDimensionDefinitions");
    set(caps.columnRetention, "columnRetention");
    set(caps.inventoryAndHud, "inventoryAndHud");
    set(caps.serverObserverFeet, "serverObserverFeet");
    set(caps.persistentChunks, "persistentChunks");
    set(caps.persistentBlocks, "persistentBlocks");
    set(caps.persistentItems, "persistentItems");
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
    set(caps.packEmbedding, "packEmbedding");
    set(caps.fmodCapture, "fmodCapture");
    set(caps.exportClock, "exportClock");
    set(caps.frameCapture, "frameCapture");
    set(caps.offlineRender, "offlineRender");
    set(caps.screenPreview, "screenPreview");
    set(caps.blockRaycast, "blockRaycast");
    set(caps.asyncExport, "asyncExport");
    set(caps.memoryAudio, "memoryAudio");
    set(caps.nativeSpatialAudio, "nativeSpatialAudio");
    set(caps.particleAging, "particleAging");
    c.thumbnailEnabled = c.exportEnabled = enabled;
}
void setMaxPendingTasks(Context& c, std::size_t n) { Lock lock(c.mutex); c.maxTasks = n; }
void setMaxPendingCaptures(Context& c, std::size_t n) { Lock lock(c.mutex); c.maxCaptures = n; }
void setFrameCaptureAvailable(Context& c, bool available, bool forExport) {
    Lock lock(c.mutex);
    (forExport ? c.exportEnabled : c.thumbnailEnabled) = available;
    c.caps.frameCapture.available = c.exportEnabled || c.thumbnailEnabled;
}
void setSessionState(Context& c, SessionState session) { Lock lock(c.mutex); c.changeSession(std::move(session)); }
WorldGuard advanceWorldGuard(Context& c, std::int32_t dimension) {
    Lock lock(c.mutex);
    auto session = c.session;
    session.guard = {c.generation, session.guard.sessionId + 1, dimension};
    c.changeSession(std::move(session));
    return c.session.guard;
}
void setSurfaceMetrics(Context& c, SurfaceMetrics value) { Lock lock(c.mutex); c.surface = value; }
void setRenderInputs(Context& c, RenderInputs value) { Lock lock(c.mutex); c.render = std::move(value); }
void setLiveCameraPose(Context& c, CameraPose pose) {
    Lock lock(c.mutex);
    c.livePose = pose;
    c.inputs.camera.reset();
    c.inputs.playerPose.reset();
}
void setClientCameraCapture(Context& c, CameraPose pose) {
    Lock lock(c.mutex);
    c.inputs.camera = RenderedCamera{pose, {}, false, 0};
}
void setLiveActors(Context& c, std::vector<ActorState> actors) { Lock lock(c.mutex); c.inputs.actors = std::move(actors); }
void setNextBlockPickResult(Context& c, BlockPickResult result) { Lock lock(c.mutex); c.nextPick = result; }
void setBlockEntityPresence(Context& c, int x, int y, int z, bool present) {
    Lock lock(c.mutex);
    c.blockEntities[{x, y, z}] = present;
}
void setMountFailures(Context& c, std::vector<Error> failures) { Lock lock(c.mutex); c.mountFailures = std::move(failures); }
void setPersistentCodecReady(Context& c, bool ready) { Lock lock(c.mutex); c.codec = ready; }
void setLaunchWorldStatus(Context& c, LaunchStatus status) { Lock lock(c.mutex); c.launch = std::move(status); }
void setDimensionChangeStatus(Context& c, DimensionStatus status) {
    Lock lock(c.mutex);
    c.session.waitingForDimensionAck = status.waitingForAck;
    c.dimension = std::move(status);
}
void setRecordingInputs(Context& c, RecordingInputs inputs) {
    Lock lock(c.mutex);
    c.session.localViewSampleRate = inputs.localViewSampleRate;
    c.inputs = std::move(inputs);
    c.residentSubChunks.clear();
}
RecordingInputs recordingInputs(Context& c) { Lock lock(c.mutex); return c.inputs; }
RecordingState recordingState(Context& c) {
    Lock lock(c.mutex);
    return {c.mode, c.mode != PacketCaptureMode::Off, c.mode == PacketCaptureMode::Paused, c.replay.simulation.isolated};
}
ReplayState replayState(Context& c) { Lock lock(c.mutex); return c.replay; }
Actions actions(Context& c) { Lock lock(c.mutex); return c.actions; }
void failNextCall(Context& c, std::string primitive, ErrorCode code, std::string reason) {
    Lock lock(c.mutex);
    if (code == ErrorCode::None) c.failures.erase(primitive);
    else c.failures.insert_or_assign(primitive, c.error(code, primitive, std::move(reason)));
}
void failNextReplayCall(Context& c, std::string name, ErrorCode code, std::string reason) {
    failNextCall(c, std::move(name), code, std::move(reason));
}
void failNextRecordingCall(Context& c, std::string name, ErrorCode code, std::string reason) {
    failNextCall(c, std::move(name), code, std::move(reason));
}

void emitClientTick(Context& c, TickSample tick) {
    Lock lock(c.mutex);
    if (tick.guard == WorldGuard{}) tick.guard = c.session.guard;
    if (tick.guard != c.session.guard) return;
    auto& mode = c.replay.simulation;
    if (mode.gateClientTicks) {
        if (!mode.grantTick || (tick.offlineTick && tick.offlineTick != mode.grantTick)) return;
        tick.offlineTick = std::exchange(mode.grantTick, {});
    }
    if (!tick.steadyTimeNs) tick.steadyTimeNs = c.steady;
    c.actions.ticks.push_back(tick);
    c.emit(lock, &Events::tick, tick, "tick");
}
void emitClientUpdate(Context& c, ClientUpdateSample sample) {
    Lock lock(c.mutex);
    if (sample.guard == WorldGuard{}) sample.guard = c.session.guard;
    if (sample.guard != c.session.guard) return;
    if (!sample.steadyTimeNs) sample.steadyTimeNs = c.steady;
    c.actions.updates.push_back(sample);
    c.emit(lock, &Events::update, sample, "update");
}
void emitDimensionTransitionPending(Context& c, std::int32_t id) {
    Lock lock(c.mutex);
    c.emit(lock, &Events::dimensionPending, id, "dimensionPending");
}
void emitLocalViewFrame(Context& c, float alpha) {
    Lock lock(c.mutex);
    if (c.mode == PacketCaptureMode::Paused || c.replay.simulation.isolated) return;
    c.emit(lock, &Events::localViewSample, alpha, "localViewSample");
}
void emitMemorySound(Context& c, MemorySoundEvent sound) {
    Lock lock(c.mutex);
    if (sound.guard == WorldGuard{}) sound.guard = c.session.guard;
    if (sound.guard != c.session.guard || c.mode == PacketCaptureMode::Paused || c.replay.simulation.isolated) return;
    c.emit(lock, &Events::memorySound, sound, "memorySound");
}
void emitPacket(Context& c, PacketView packet) {
    Lock lock(c.mutex);
    if (packet.guard == WorldGuard{}) packet.guard = c.session.guard;
    if (!packet.connectionId) packet.connectionId = c.session.connectionId;
    if (packet.guard != c.session.guard || packet.connectionId != c.session.connectionId) return;
    bool outbound = packet.direction == PacketDirection::Outbound;
    if (outbound) c.actions.outgoing.push_back({packet.packetId, std::string(packet.payload), packet.guard});
    if (c.mode == PacketCaptureMode::Off) return;
    if (c.mode == PacketCaptureMode::ReplayRequests && (!outbound || packet.packetId != core::protocol::PacketIds::SubChunkRequestPacket)) return;
    c.emit(lock, &Events::packet, packet, "packet");
}
void pushSubChunkRequest(Context& c, std::string payload) {
    PacketView packet;
    packet.packetId = core::protocol::PacketIds::SubChunkRequestPacket;
    packet.direction = PacketDirection::Outbound;
    packet.payload = payload;
    emitPacket(c, packet);
}
void emitSessionChanged(Context& c, SessionState session) {
    Lock lock(c.mutex);
    if (session.guard == WorldGuard{}) session.guard = c.session.guard;
    if (session.guard.generation < c.session.guard.generation) return;
    c.changeSession(session);
    c.emit(lock, &Events::sessionChanged, session, "sessionChanged");
}
void emitCapabilitiesChanged(Context& c, CapabilitySnapshot caps) {
    Lock lock(c.mutex);
    if (caps.gameVersion.empty()) caps.gameVersion = c.version;
    c.caps = caps;
    c.thumbnailEnabled = c.exportEnabled = caps.frameCapture.available;
    c.emit(lock, &Events::capabilitiesChanged, caps, "capabilitiesChanged");
}
bool runNextTask(Context& c) {
    Lock lock(c.mutex);
    if (c.tasks.empty() || c.resetting) return false;
    finishTask(c, lock, TaskOutcome::Executed);
    return true;
}
bool completeNextFrameCapture(Context& c, bool succeed) {
    Lock lock(c.mutex);
    if (c.captures.empty() || c.resetting || c.closingRender) return false;
    finishFrame(c, lock, take(c.captures), succeed ? ErrorCode::None : ErrorCode::Failed);
    return true;
}
bool completeNextRender(Context& c, bool succeed) {
    Lock lock(c.mutex);
    if (c.renders.empty() || c.resetting || c.closingRender) return false;
    finishRender(c, lock, succeed ? ErrorCode::None : ErrorCode::Failed);
    return true;
}
void emitAudioChunk(Context& c, AudioChunk chunk) {
    Lock lock(c.mutex);
    auto recording = c.active;
    if (!recording || !chunk.format.channels || !chunk.format.sampleRate || chunk.interleavedPcm.size() % chunk.format.channels) return;
    recording->frames += chunk.interleavedPcm.size() / chunk.format.channels;
    ++recording->producing;
    try { c.dispatch(lock, [&] { recording->chunk(std::move(chunk)); }); }
    catch (...) { --recording->producing; throw; }
    --recording->producing;
}
bool completeNextAudioReceipt(Context& c, TaskOutcome outcome) {
    Lock lock(c.mutex);
    return !c.resetting && finishAudio(c, lock, outcome);
}
std::vector<SentPacket> traceSentPackets(Context& c) { Lock lock(c.mutex); return c.actions.packets; }
std::vector<core::format::PersistentBlockUpdateEntry> tracePersistentBlocks(Context& c) { Lock lock(c.mutex); return c.actions.blocks; }
std::vector<core::format::PersistentItemUpdateEntry> tracePersistentItems(Context& c) { Lock lock(c.mutex); return c.actions.items; }
std::vector<core::format::EntityMoveSample> traceEntityMoves(Context& c) { Lock lock(c.mutex); return c.actions.moves; }
std::vector<MemorySoundPlayRequest> traceMemorySounds(Context& c) { Lock lock(c.mutex); return c.actions.sounds; }
std::vector<std::string> traceSnapshot(Context& c) { Lock lock(c.mutex); return c.trace; }
void clearTrace(Context& c) { Lock lock(c.mutex); c.trace.clear(); c.actions = {}; }
std::size_t inFlightCallbackCount(Context& c) { Lock lock(c.mutex); return c.inFlight; }
std::size_t sentPacketCount(Context& c) { Lock lock(c.mutex); return c.actions.packets.size(); }
std::size_t injectedSubChunkCount(Context& c) { Lock lock(c.mutex); return c.actions.subChunks.size(); }
InputAuthorityState lastInputAuthority(Context& c) { Lock lock(c.mutex); return c.input; }
std::optional<CameraPose> activeCameraOverride(Context& c) { Lock lock(c.mutex); return c.replay.view.camera.pose; }
std::optional<EnvironmentState> activeWorldEnvironment(Context& c) {
    Lock lock(c.mutex);
    return c.presented ? std::optional{c.replay.view.environment} : std::nullopt;
}
std::optional<double> exportClockOverride(Context& c) { Lock lock(c.mutex); return c.clock; }
bool exportEcoMode(Context& c) { Lock lock(c.mutex); return c.offline && c.offline->ecoMode; }
std::optional<float> activeMasterGain(Context& c) { Lock lock(c.mutex); return c.gain; }
bool forceHideHud(Context& c) { Lock lock(c.mutex); return c.replay.view.visibility.hideHud; }
std::vector<std::string> logMessages(Context& c) { Lock lock(c.mutex); return c.logs; }
void setHostState(HostState host) {
    auto& c = activeContext();
    Lock lock(c.mutex);
    c.host = std::move(host);
}
HostState hostState() {
    auto& c = activeContext();
    Lock lock(c.mutex);
    return c.host;
}
} // namespace fake
} // namespace playback::game

// ui-preview links this file together with its own host implementation.
#ifndef PLAYBACK_UI_PREVIEW_REPO_ROOT
namespace playback::ui {
core::ui::PlatformTraits traits() noexcept {
    auto& c = game::activeContext();
    std::scoped_lock lock(c.mutex);
    return c.host.traits;
}
void requestFilePick(core::ui::FilePickRequest request, core::ui::FilePickCallback callback) {
    auto& c = game::activeContext();
    std::optional<std::filesystem::path> result;
    {
        std::scoped_lock lock(c.mutex);
        c.host.lastPick = std::move(request);
        result = std::exchange(c.host.pickResult, {});
    }
    if (callback) callback(std::move(result));
}
bool revealPath(std::filesystem::path const& path) {
    auto& c = game::activeContext();
    std::scoped_lock lock(c.mutex);
    c.host.revealed = path;
    return c.host.traits.supportsRevealPath;
}
core::ui::UiFontPaths uiFontPaths() {
    auto& c = game::activeContext();
    std::scoped_lock lock(c.mutex);
    return c.host.fonts;
}
bool requestDeferredWindowClose() {
    auto& c = game::activeContext();
    std::scoped_lock lock(c.mutex);
    c.host.closeRequested = true;
    return c.host.allowClose;
}
} // namespace playback::ui
#endif
