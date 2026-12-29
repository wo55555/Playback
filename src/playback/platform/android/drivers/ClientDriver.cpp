#include "playback/platform/android/mc/ClientInternal.h"

#include "playback/core/events/LifecycleBus.h"
#include "playback/core/replay/ReplayReloadState.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/platform/android/mc/Context.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace playback::platform::android::detail {
enum class LevelSimPauseResult : uint8_t { Applied, NoLevel, Failed };
LevelSimPauseResult trySetLevelSimPausedWithStatus(AndroidGameRuntime& rt, bool paused);
bool                trySetReplaySimTimeScale(AndroidGameRuntime& rt, float scale);
} // namespace playback::platform::android::detail

namespace playback::platform::android::mc::detail {
game::LocalPlayerRemapResult remapNativeLocalPlayerPacket(
    game::Context&                    ctx,
    uint16_t                          packetId,
    std::string_view                  payload,
    game::LocalPlayerRemapSpec const& spec,
    std::optional<uint32_t>           serializationMode
);
} // namespace playback::platform::android::mc::detail

namespace playback::game::client {
namespace {
class AndroidClientSessionDriver final : public game::IClientSessionCap {
    Context& mContext;

public:
    explicit AndroidClientSessionDriver(Context& c) noexcept : mContext(c) {}
    Status setSimulationMode(SimulationMode const&) override;
    Result<Ticket> postToGameThread(WorldGuard, std::function<void()>, std::function<void(TaskOutcome)>) override;
    CapabilityBits capabilityBits() noexcept override;
    CapabilitySnapshot capabilities() override;
    SessionState sessionState() override;
    bool popTopScreenIfExpected(std::span<std::string_view const> expected) override;
};

class AndroidClientPacketDriver final : public game::IClientPacketCap {
    Context& mContext;

public:
    explicit AndroidClientPacketDriver(Context& c) noexcept : mContext(c) {}
    Status installEvents(Events) override;
    Status uninstallEvents() override;
    Status setPacketCaptureMode(PacketCaptureMode) override;
    LocalPlayerRemapResult remapLocalPlayerPacket(
        std::uint16_t, std::string_view, LocalPlayerRemapSpec const&, std::optional<std::uint32_t>
    ) override;
};

Status AndroidClientPacketDriver::installEvents(Events events) {
    auto& c = mContext;
    if (!events.tick || !events.update || !events.packet || !events.sessionChanged || !events.capabilitiesChanged
        || !events.dimensionPending || !events.localViewSample || !events.memorySound)
        return failure(ErrorCode::InvalidArgument, "installEvents", "All eight handlers required");
    if (!runtime().isInitialized() || runtime().isStopping()) return unavailable("installEvents");
    auto slot = std::make_shared<Events>(std::move(events));
    {
        std::lock_guard lock(c.mutex);
        if (c.events) return failure(ErrorCode::Busy, "installEvents", "Events already installed");
    }
    if (&c == &activeContext() && !runtime().isExportClockHooksInstalled() && runtime().isOfflineRenderClockAvailable())
        c.ownsSceneHook = runtime().setExportClockHooksEnabled(true);
    (void)mc::cachedCapabilities(c);
    std::lock_guard lock(c.mutex);
    if (c.events) return failure(ErrorCode::Busy, "installEvents", "Events already installed");
    if (!c.fence->owner) {
        c.fence        = std::make_shared<CallbackFence>();
        c.fence->owner = &c;
    }
    c.events = std::move(slot);
    return okStatus();
}
Status AndroidClientPacketDriver::uninstallEvents() {
    auto& c = mContext;
    std::shared_ptr<CallbackFence> fence;
    std::shared_ptr<Events>        old;
    decltype(c.tasks)              pending;
    std::function<void(Status)>    observer;
    std::shared_ptr<std::atomic_bool> observerCancel;
    bool                           wasGated = false;
    bool                           wasLevelPaused = false;
    bool                           wasSimPaused = false;
    bool                           wasIsolated = false;
    bool                           wasJoined = false;
    bool                           resetTimeScale = false;
    {
        std::lock_guard lock(c.mutex);
        fence = c.fence;
        if (CallbackLease::inside(fence.get())) return failure(ErrorCode::Busy, "uninstallEvents", "Inside callback");
        std::lock_guard gate(fence->mutex);
        fence->owner = nullptr;
        if (fence->active) return failure(ErrorCode::Busy, "uninstallEvents", "Callbacks in flight");
        old.swap(c.events);
        c.seekPending.reset();
        wasGated       = c.simulation.gateClientTicks;
        wasLevelPaused = c.simulation.levelPaused;
        wasSimPaused   = c.simulation.paused;
        wasIsolated    = c.simulation.isolated;
        wasJoined      = c.simulation.joined;
        resetTimeScale = c.simulation.timeScale != 1.f;
        c.simulation   = {};
        c.claimedGrant.reset();
        c.consumedGrant.reset();
        pending.swap(c.tasks);
        observerCancel.swap(c.observerCancel);
        observer = std::move(c.observerDone);
    }
    auto& rt = runtime();
    rt.cancelObserverServerTeleport(observerCancel);
    if (wasGated) rt.endOfflineTickGate();
    if (wasIsolated || wasJoined) rt.setReplayIsolation(false, false, false);
    if (rt.isInitialized() && !rt.isStopping()) {
        if (wasLevelPaused) rt.setLevelSimPaused(false);
        if (wasSimPaused) rt.setSimPaused(false);
        if (resetTimeScale) rt.setSimTimeScale(1.f);
    }
    for (auto& [id, done] : pending)
        if (done) try {
                done(TaskOutcome::Shutdown);
            } catch (...) {}
    if (observer) try {
            observer(failure(ErrorCode::Cancelled, "setServerObserverFeet", "Shutdown"));
        } catch (...) {}
    return okStatus();
}
Status AndroidClientPacketDriver::setPacketCaptureMode(PacketCaptureMode mode) {
    auto& c = mContext;
    auto& rt = runtime();
    if (mode != PacketCaptureMode::Off && !rt.isPacketCaptureReady()) return unavailable("setPacketCaptureMode");
    {
        std::lock_guard lock(c.mutex);
        c.mode = mode;
    }
    rt.setRecordingPacketsActive(mode != PacketCaptureMode::Off);
    return okStatus();
}
Status AndroidClientSessionDriver::setSimulationMode(SimulationMode const& next) {
    auto& c = mContext;
    return onGameThread(c, "setSimulationMode", {}, [&](Runtime& rt) -> Status {
        core::replay::SimulationModeTransition plan;
        bool wasGated;
        bool prevLevelPaused;
        bool timeScaleChanged;
        {
            std::lock_guard lock(c.mutex);
            wasGated         = c.simulation.gateClientTicks;
            prevLevelPaused  = c.simulation.levelPaused;
            timeScaleChanged = c.simulation.timeScale != next.timeScale;
            plan = core::replay::planSimulationModeTransition(
                c.simulation, next, c.claimedGrant, c.consumedGrant, core::replay::kPlatformAllowZeroGrantTick
            );
        }
        if (plan.decision == core::replay::SimulationModeDecision::Invalid)
            return failure(ErrorCode::InvalidArgument, "setSimulationMode", "Invalid tick grant or scale");
        if (plan.decision == core::replay::SimulationModeDecision::Busy)
            return failure(ErrorCode::Busy, "setSimulationMode", "Tick grant pending");
        bool const beganGate = next.gateClientTicks && !wasGated;
        if (beganGate && !rt.beginOfflineTickGate()) return unavailable("beginOfflineTickGate");
        bool appliedLevelPaused = false;
        if (plan.levelPausedChanged || plan.simPausedChanged || plan.startingSession) {
            static std::atomic<bool> sLoggedLevelPauseFail{false};
            using platform::android::detail::LevelSimPauseResult;
            auto const pauseResult = platform::android::detail::trySetLevelSimPausedWithStatus(rt, next.levelPaused);
            auto const pauseApply  = pauseResult == LevelSimPauseResult::Applied
                                       ? core::replay::LevelSimPauseApplyResult::Applied
                                   : pauseResult == LevelSimPauseResult::NoLevel
                                       ? core::replay::LevelSimPauseApplyResult::NoLevel
                                       : core::replay::LevelSimPauseApplyResult::Failed;
            bool const pauseOk = core::replay::shouldCommitLevelSimPause(pauseApply, next.levelPaused);
            if (!pauseOk) {
                if (beganGate) rt.endOfflineTickGate();
                if (!sLoggedLevelPauseFail.exchange(true, std::memory_order_acq_rel)) {
                    playback::log::error(
                        c,
                        "AndroidClientSessionDriver: setLevelSimPaused({}) failed; leaving simulation mode uncommitted for retry",
                        next.levelPaused
                    );
                }
                return failure(ErrorCode::Failed, "setSimulationMode", "setLevelSimPaused failed");
            }
            appliedLevelPaused = pauseApply == core::replay::LevelSimPauseApplyResult::Applied
                              && next.levelPaused != prevLevelPaused;
            sLoggedLevelPauseFail.store(false, std::memory_order_release);
        }
        if (timeScaleChanged || plan.startingSession) {
            static std::atomic<bool> sLoggedTimeScaleFail{false};
            bool const timeScaleOk = platform::android::detail::trySetReplaySimTimeScale(rt, next.timeScale);
            if (!timeScaleOk) {
                if (appliedLevelPaused) {
                    (void)platform::android::detail::trySetLevelSimPausedWithStatus(rt, prevLevelPaused);
                }
                if (beganGate) rt.endOfflineTickGate();
                if (!sLoggedTimeScaleFail.exchange(true, std::memory_order_acq_rel)) {
                    playback::log::warn(
                        c,
                        "AndroidClientSessionDriver: setSimTimeScale({}) failed; leaving simulation mode uncommitted for retry",
                        next.timeScale
                    );
                }
                return failure(ErrorCode::Failed, "setSimulationMode", "setSimTimeScale failed");
            }
            sLoggedTimeScaleFail.store(false, std::memory_order_release);
        }
        if (wasGated && !next.gateClientTicks) rt.endOfflineTickGate();
        rt.setReplayIsolation(next.isolated, next.joined, next.suppressServerSubTick);
        if (plan.simPausedChanged || plan.startingSession) rt.setSimPaused(next.paused);
        std::lock_guard lock(c.mutex);
        c.simulation    = plan.nextMode;
        c.claimedGrant  = plan.nextClaimedGrant;
        c.consumedGrant = plan.nextConsumedGrant;
        if (plan.clearSeekPending) c.seekPending.reset();
        return okStatus();
    });
}
Result<Ticket> AndroidClientSessionDriver::postToGameThread(
    WorldGuard g, std::function<void()> task, std::function<void(TaskOutcome)> done
) {
    auto& c = mContext;
    if (!task || !done) return failure(ErrorCode::InvalidArgument, "postToGameThread", "Missing callback");
    if (!runtime().isInitialized() || runtime().isStopping()) return unavailable("postToGameThread");
    Ticket                         id = c.ticket();
    std::shared_ptr<CallbackFence> fence;
    {
        std::lock_guard lock(c.mutex);
        if (!c.fence->owner || c.tasks.size() >= 128)
            return failure(ErrorCode::Busy, "postToGameThread", "Queue closed or full");
        fence = c.fence;
        c.tasks.emplace(id.sequence, std::move(done));
    }
    auto claim = std::shared_ptr<bool>(new bool(false), [fence, id](bool* ran) {
        bool evicted = !*ran;
        delete ran;
        if (!evicted) return;
        CallbackLease lease(fence);
        if (!lease.owner) return;
        std::function<void(TaskOutcome)> finish;
        {
            std::lock_guard lock(lease.owner->mutex);
            auto            node = lease.owner->tasks.extract(id.sequence);
            if (node) finish = std::move(node.mapped());
        }
        if (finish) try {
                finish(TaskOutcome::Evicted);
            } catch (...) {}
    });
    runtime().enqueueGameThreadCallback([fence, id, g, claim, task = std::move(task)] {
        *claim = true;
        CallbackLease lease(fence);
        if (!lease.owner) return;
        auto&                            ctx = *lease.owner;
        std::function<void(TaskOutcome)> finish;
        {
            std::lock_guard lock(ctx.mutex);
            auto            node = ctx.tasks.extract(id.sequence);
            if (!node) return;
            finish = std::move(node.mapped());
        }
        auto outcome = TaskOutcome::Cancelled;
        if (g == currentGuard(ctx)) {
            try {
                task();
                outcome = TaskOutcome::Executed;
            } catch (...) {
                outcome = TaskOutcome::Rejected;
            }
        }
        try {
            finish(outcome);
        } catch (...) {}
    });
    return id;
}
bool AndroidClientSessionDriver::popTopScreenIfExpected(std::span<std::string_view const> expected) {
    auto& rt = runtime();
    if (expected.empty() || !rt.isInitialized() || rt.isStopping()) return false;
    // Off-thread the runtime accepts a single name for deferred validation.
    if (!rt.isOnGameThread()) {
        auto const top = rt.currentTopScreen();
        return !top.empty() && std::ranges::find(expected, top) != expected.end() && rt.popTopScreenIfExpected(top);
    }
    return std::ranges::any_of(expected, [&](auto name) { return rt.popTopScreenIfExpected(name); });
}

CapabilityBits AndroidClientSessionDriver::capabilityBits() noexcept {
    auto& c = mContext;
    CapabilityBits bits{};
    try {
        (void)mc::cachedCapabilities(c, &bits);
    } catch (...) {
        return {};
    }
    return bits;
}
CapabilitySnapshot AndroidClientSessionDriver::capabilities() { return *mc::cachedCapabilities(mContext); }
SessionState AndroidClientSessionDriver::sessionState() {
    auto& ctx = mContext;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto&        rt        = platform::android::AndroidGameRuntime::instance();
    const auto   world     = rt.activeWorldIdentity();
    const auto   identity  = rt.readLocalIdentity();
    const auto   dimension = rt.readDimensionTransitionSnapshot();
    SessionState state;
    state.inWorld         = rt.isInWorld();
    state.inServer        = rt.isInServer();
    state.localServerBusy = rt.isAnyServerActive();
    state.leaveDone       = rt.isLeaveGameDone();
    state.networkReady   = rt.isPacketReplayReady() && !rt.isStopping();
    const auto sessionId = rt.worldSessionId();
    {
        std::lock_guard lock(ctx.mutex);
        state.guard         = {ctx.generation, sessionId, dimension.localDimensionId};
        state.replayPreview = ctx.presentationGuard == state.guard && ctx.presentation.visibility.screenPreview;
    }
    state.screenName = rt.currentTopScreen();
    // Unknown must not look like an idle queue to evaluatePendingReload. Only the
    // game thread can dereference the live scene stack.
    state.scheduledPopCount = platform::android::detail::readScheduledPopCount(
        rt, ctx.clientInstance.load(std::memory_order_acquire)
    );
    bool const prevNonHud =
        (rt.topScreenFlags() & platform::android::AndroidGameRuntime::kTopScreenFlagNonHud) != 0;
    state.screenOpen = state.scheduledPopCount > 0
                    || (!state.screenName.empty() && state.screenName != "hud_screen")
                    || (state.screenName.empty() && prevNonHud);
    state.localViewSampleRate    = rt.localViewSampleRate();
    state.connectionId           = rt.connectionId();
    state.loadingScreenVisible   = dimension.loadingScreenVisible;
    state.waitingForDimensionAck = dimension.waitingForAck;
    state.playerAvailable        = dimension.playerAvailable;
    state.clientAvailable        = dimension.clientAvailable;
    state.readyToRender          = dimension.readyToRender;
    bool const hasWorldIdentity  = state.guard.sessionId && world.worldSessionId == state.guard.sessionId;
    state.screenModelReady       = !rt.isStopping() && rt.capabilityFlags().hasScreenModel;
    state.onStartMenu            = state.screenName == "start_screen";
    // Android has no isOnSceneStack anchor. Only infer a covered start menu for the
    // same post-leave Play/Ore UI screens that the return path can safely pop.
    state.startMenuOnStack = core::replay::inferClientStartMenuOnStack(
        state.onStartMenu, state.inWorld, state.leaveDone, state.loadingScreenVisible, state.screenName
    );
    state.gameType = -1;
    if (!hasWorldIdentity) {
        return state;
    }
    state.worldName  = world.worldName;
    state.levelId    = world.levelId;
    state.worldReady = core::events::isClientWorldReady(
        state,
        {.identity       = hasWorldIdentity,
         .tickReady      = rt.isClientTickReady(),
         .chunkReady     = true,
         .dimensionValid = state.guard.dimensionId >= 0}
    );
    if (identity.worldSessionId == state.guard.sessionId) {
        state.gameType       = identity.playerAvailable ? identity.gameType : -1;
        state.localActorId   = identity.uniqueId.value_or(0);
        state.localRuntimeId = identity.runtimeId.value_or(0);
        if (identity.uuid)
            std::copy(identity.uuid->begin(), identity.uuid->end(), state.localPlayerUuid.emplace().begin());
        state.localIdentityTrusted = identity.isValid();
    }
    return state;
#else
    std::lock_guard lock(ctx.mutex);
    return ctx.session;
#endif
}

LocalPlayerRemapResult AndroidClientPacketDriver::remapLocalPlayerPacket(
    std::uint16_t               packetId,
    std::string_view            payload,
    LocalPlayerRemapSpec const& spec,
    std::optional<std::uint32_t> serializationMode
) {
    return platform::android::mc::detail::remapNativeLocalPlayerPacket(mContext, packetId, payload, spec, serializationMode);
}
} // namespace
} // namespace playback::game::client

namespace playback::platform::android::drivers {
std::unique_ptr<game::IClientSessionCap> makeClientSessionDriver(game::Context& c) {
    return std::make_unique<game::client::AndroidClientSessionDriver>(c);
}
std::unique_ptr<game::IClientPacketCap> makeClientPacketDriver(game::Context& c) {
    return std::make_unique<game::client::AndroidClientPacketDriver>(c);
}
} // namespace playback::platform::android::drivers
