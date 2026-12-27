#include "playback/platform/android/mc/ClientInternal.h"

#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/platform/android/mc/Context.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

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
    {
        std::lock_guard lock(c.mutex);
        fence = c.fence;
        if (CallbackLease::inside(fence.get())) return failure(ErrorCode::Busy, "uninstallEvents", "Inside callback");
        std::lock_guard gate(fence->mutex);
        fence->owner = nullptr;
        if (fence->active) return failure(ErrorCode::Busy, "uninstallEvents", "Callbacks in flight");
        old.swap(c.events);
        c.seekPending.reset();
        c.returnToStartScreenDeadline.reset();
        pending.swap(c.tasks);
        observerCancel.swap(c.observerCancel);
        observer = std::move(c.observerDone);
    }
    runtime().cancelObserverServerTeleport(observerCancel);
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
        {
            std::lock_guard lock(c.mutex);
            wasGated = c.simulation.gateClientTicks;
            plan = core::replay::planSimulationModeTransition(
                c.simulation, next, c.claimedGrant, c.consumedGrant, /*allowZeroGrantTick=*/false
            );
        }
        if (plan.decision == core::replay::SimulationModeDecision::Invalid)
            return failure(ErrorCode::InvalidArgument, "setSimulationMode", "Invalid tick grant or scale");
        if (plan.decision == core::replay::SimulationModeDecision::Busy)
            return failure(ErrorCode::Busy, "setSimulationMode", "Tick grant pending");
        if (next.gateClientTicks && !wasGated && !rt.beginOfflineTickGate()) return unavailable("beginOfflineTickGate");
        if (wasGated && !next.gateClientTicks) rt.endOfflineTickGate();
        rt.setReplayIsolation(next.isolated, next.joined, next.suppressServerSubTick);
        rt.setSimTimeScale(next.timeScale);
        if (plan.simPausedChanged || plan.startingSession) rt.setSimPaused(next.paused);
        if (plan.levelPausedChanged || plan.simPausedChanged || plan.startingSession)
            rt.setLevelSimPaused(next.levelPaused);
        std::lock_guard lock(c.mutex);
        c.simulation    = plan.nextMode;
        c.claimedGrant  = plan.nextClaimedGrant;
        c.consumedGrant = plan.nextConsumedGrant;
        if (!next.isolated || !next.joined) c.seekPending.reset();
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
    state.inWorld        = rt.isInWorld();
    state.inServer       = rt.isInServer();
    state.leaveDone      = rt.isLeaveGameDone();
    state.networkReady   = rt.isPacketReplayReady() && !rt.isStopping();
    const auto sessionId = rt.worldSessionId();
    {
        std::lock_guard lock(ctx.mutex);
        state.guard         = {ctx.generation, sessionId, dimension.localDimensionId};
        state.replayPreview = ctx.presentationGuard == state.guard && ctx.presentation.visibility.screenPreview;
    }
    state.screenName             = rt.currentTopScreen();
    state.screenOpen             = !state.screenName.empty() && state.screenName != "hud_screen";
    state.localViewSampleRate    = rt.localViewSampleRate();
    state.connectionId           = rt.connectionId();
    state.loadingScreenVisible   = dimension.loadingScreenVisible;
    state.waitingForDimensionAck = dimension.waitingForAck;
    state.playerAvailable        = dimension.playerAvailable;
    state.clientAvailable        = dimension.clientAvailable;
    state.readyToRender          = dimension.readyToRender;
    bool const hasWorldIdentity  = state.guard.sessionId && world.worldSessionId == state.guard.sessionId;
    constexpr auto                                              kPopCooldown = std::chrono::milliseconds(500);
    static std::optional<std::chrono::steady_clock::time_point> lastReturnToStartPop;
    static std::optional<std::chrono::steady_clock::time_point> lastReturnToStartDeadline;
    bool                                                        checkReturnToStart = false;
    {
        std::string_view const activeLevelId =
            hasWorldIdentity ? std::string_view(world.levelId) : std::string_view{};
        std::lock_guard lock(ctx.mutex);
        if (auto& deadline = ctx.returnToStartScreenDeadline; deadline) {
            if (lastReturnToStartDeadline != deadline) {
                lastReturnToStartDeadline = deadline;
                lastReturnToStartPop.reset();
            }
            auto const now = std::chrono::steady_clock::now();
            bool const arrivedStart =
                !state.inWorld && state.leaveDone && !state.loadingScreenVisible && state.screenName == "start_screen";
            bool const isNormalWorld =
                state.inWorld && !activeLevelId.empty() && !core::replay::isReplayWorldId(activeLevelId);
            bool const isPlayOrOreUi = game::isReturnToStartPoppableScreen(state.screenName);
            bool const popReady = !lastReturnToStartPop || (now - *lastReturnToStartPop) >= kPopCooldown;
            if (arrivedStart || now >= *deadline || isNormalWorld) {
                deadline.reset();
                lastReturnToStartPop.reset();
                lastReturnToStartDeadline.reset();
            } else if (rt.isOnGameThread() && !state.inWorld && state.leaveDone && !state.loadingScreenVisible
                       && isPlayOrOreUi && popReady) {
                checkReturnToStart = true;
            }
        } else if (lastReturnToStartPop || lastReturnToStartDeadline) {
            lastReturnToStartPop.reset();
            lastReturnToStartDeadline.reset();
        }
    }
    if (checkReturnToStart) {
        bool const popped = rt.popTopScreenIfExpected(state.screenName);
        auto refreshedScreen = rt.currentTopScreen();
        if (refreshedScreen != state.screenName) {
            state.screenName = std::move(refreshedScreen);
            state.screenOpen = !state.screenName.empty() && state.screenName != "hud_screen";
        }
        bool const arrivedStart =
            !state.inWorld && state.leaveDone && !state.loadingScreenVisible && state.screenName == "start_screen";
        std::lock_guard lock(ctx.mutex);
        if (arrivedStart) {
            ctx.returnToStartScreenDeadline.reset();
            lastReturnToStartPop.reset();
            lastReturnToStartDeadline.reset();
        } else if (popped) {
            lastReturnToStartPop = std::chrono::steady_clock::now();
        }
    }
    state.screenModelReady = !rt.isStopping() && rt.capabilityFlags().hasScreenModel;
    state.onStartMenu      = state.screenName == "start_screen";
    // Android has no isOnSceneStack anchor. Only infer a covered start menu for the
    // same post-leave Play/Ore UI screens that the return path can safely pop.
    state.startMenuOnStack = state.onStartMenu
                          || (!state.inWorld && state.leaveDone && !state.loadingScreenVisible
                              && game::isReturnToStartPoppableScreen(state.screenName));
    // Unknown must not look like an idle queue to evaluatePendingReload. Only the
    // game thread can dereference the live scene stack, including after a pop above.
    state.scheduledPopCount = -1;
    if (rt.isOnGameThread() && rt.hasScreenPreviewHooks()) {
        namespace detail = platform::android::detail;
        auto const& a      = rt.anchors();
        auto*       ci     = ctx.clientInstance.load(std::memory_order_acquire);
        auto const  offset = detail::resolveCiSceneStackOff(a);
        auto* stack = detail::isSanePtr(ci) && offset >= 0 ? detail::readField<void*>(ci, offset) : nullptr;
        if (detail::isSanePtr(stack) && detail::isSaneAddr(a.vtableSceneStack)
            && mc::stripTag(detail::readField<uintptr_t>(stack, 0)) == mc::stripTag(a.vtableSceneStack)
            && detail::isCodePtrInImage(a.sceneStackGetScheduledPopCountVa, a)) {
            auto const count = reinterpret_cast<uint32_t (*)(void*)>(mc::stripTag(a.sceneStackGetScheduledPopCountVa));
            state.scheduledPopCount = static_cast<int32_t>(count(stack));
        }
    }
    state.gameType = -1;
    if (!hasWorldIdentity) {
        return state;
    }
    state.worldName  = world.worldName;
    state.levelId    = world.levelId;
    state.worldReady = state.inWorld && rt.isClientTickReady() && state.readyToRender && state.playerAvailable
                    && state.clientAvailable && !state.loadingScreenVisible && !state.waitingForDimensionAck
                    && state.guard.dimensionId >= 0;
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
