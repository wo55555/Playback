#include "playback/platform/windows/mc/Context.h"
#include "ll/api/thread/ServerThreadExecutor.h"
#include "mc/client/game/IClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/gui/SceneType.h"
#include "mc/client/gui/screens/interfaces/ISceneStack.h"
#include "mc/client/particlesystem/particle/ParticleSystemEngine.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/deps/core/file/PathView.h"
#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/utility/FilePathManager.h"
#include "mc/entity/components/LocalPlayerDimensionWaitComponent.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/platform/UUID.h"
#include "mc/server/NetworkChunkPublisher.h"
#include "mc/world/level/DimensionManager.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/dimension/DimensionDefinitionGroup.h"
#include "mc/world/level/storage/LevelData.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/ObserverReadbackPolicy.h"
#include "playback/core/replay/ObserverSync.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/SeekFreezeHooks.h"
#include "playback/platform/windows/audio/MemorySoundHooks.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"
#include "playback/platform/windows/game/compat/McSdkCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/platform/windows/visuals/ReplaySubjectHideHooks.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayWorldEnvState.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace playback::exporting {
// Defined in IdleDetectionHooks.cpp until hoisted to IdleDetectionHooks.h (outside this edit scope).
void flushPendingNativePauseMenu() noexcept;
} // namespace playback::exporting

namespace playback::game {
namespace native {
namespace {
// The active context's mutex serializes binding, cancellation and server-thread refills.
struct ObserverPulse {
    core::replay::ServerSubTickAllowance ticks;
    WorldGuard                          guard{};
    Level const*                        level{};

    void reset() noexcept {
        ticks.reset();
        level = nullptr;
    }
};
ObserverPulse observerPulse;
} // namespace

uint64_t cancelServerObserver(Context& c) {
    std::lock_guard lock(c.mutex);
    observerPulse.reset();
    return c.observerServerGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
}

bool allowServerSubTick(Context& c, Level const* level) {
    std::lock_guard lock(c.mutex);
    if (!c.simulation.suppressServerSubTick || !level) return true;
    auto const& levelId = level->getLevelId();
    if (!core::replay::isReplayWorldId(levelId) || levelId != c.launch.levelId) return true;
    if (observerPulse.level != level || observerPulse.guard != c.session.guard || !c.events) {
        observerPulse.reset();
        return false;
    }
    return observerPulse.ticks.tryConsume();
}

namespace {
CapabilitySnapshot probe(Context& c, SessionState const& s) {
    CapabilitySnapshot a;
    a.gameVersion = system::gameVersion(c);
    auto leaf     = [&](bool available, char const* name) {
        return CapabilityState{available, a.gameVersion, name, available ? "" : "Native prerequisite unavailable"};
    };
    bool live                    = s.playerAvailable && s.inWorld;
    bool renderer                = c.renderer && isOk(render::surfaceMetrics(c));
    a.clientTick                 = leaf(c.onOwner(), "client.tick");
    a.packetCapture              = leaf(compat::packetReadPatchesHealthy(), "client.packetCapture");
    a.packetCodec                = leaf(system::protocolVersion(c) > 0, "protocol.packetCodec");
    a.packetReplay               = leaf(c.networkHandler != nullptr, "world.applyPacket");
    a.worldLaunch                = leaf(s.clientAvailable && s.screenModelReady, "world.launchReplayWorld");
    a.dimensionChange            = leaf(live && bool(serverLevel()), "world.changeDimension");
    a.readColumnState            = leaf(live && bool(local()->getDimension().mChunkSource), "world.readColumnState");
    a.serializeItemRegistry      = leaf(live, "world.serializeItemRegistry");
    a.installDimensionDefinition = leaf(live && dimensionBindings(), "world.installDimensionDefinition");
    a.registerDimension          = leaf(live && dimensionBindings(), "world.registerDimension");
    a.readDimensionDefinitions   = leaf(live && dimensionBindings(), "world.readDimensionDefinitions");
    a.columnRetention            = leaf(a.readColumnState.available, "world.retainColumn");
    a.inventoryAndHud            = leaf(live, "world.readInventoryAndHud");
    a.serverObserverFeet         = leaf(live && bool(serverLevel()), "view.setServerObserverFeet");
    a.worldSnapshot              = leaf(s.worldReady, "world.serializeColumn");
    for (auto* dep :
         {&a.readColumnState,
          &a.serializeItemRegistry,
          &a.installDimensionDefinition,
          &a.registerDimension,
          &a.readDimensionDefinitions,
          &a.inventoryAndHud,
          &a.packetCodec})
        if (!dep->available) {
            a.worldSnapshot = *dep;
            break;
        }
    a.chunkInjection = leaf(live && clientInstance()->getLevelRenderer(), "world.markChunkDirty");
    for (auto* dep : {&a.readColumnState, &a.columnRetention, &a.packetReplay})
        if (!dep->available) {
            a.chunkInjection = *dep;
            break;
        }
    a.persistentChunks    = a.readColumnState;
    a.persistentBlocks    = leaf(live, "world.applyPersistentBlockUpdates");
    a.persistentItems     = leaf(live, "world.applyPersistentItemUpdate");
    a.entityInterpolation = leaf(live, "world.resetEntityInterpolation");
    a.blockRaycast        = leaf(live, "world.pickBlock");
    a.observerPose        = leaf(live, "view.setObserverFeet");
    a.cameraRoll          = leaf(editor::graphics::isCameraRenderInstalled(), "view.cameraRoll");
    a.hideParticles       = leaf(visuals::isReplayParticleHideHooked(), "view.hideParticles");
    a.solidSky =
        leaf(visuals::areReplaySolidSkyHooksReady() && visuals::isReplaySolidSkyRendererSupported(), "view.solidSky");
    a.subjectHidden      = leaf(live && visuals::isSubjectHideHooksInstalled(), "view.hideSubject");
    a.firstPersonHands   = leaf(visuals::isReplayFirstPersonHandsInstalled(), "view.firstPersonHands");
    a.observerSkinHud    = leaf(live, "view.mirror");
    auto* levelRenderer  = live ? clientInstance()->getLevelRenderer() : nullptr;
    a.particleAging      = leaf(levelRenderer && levelRenderer->mParticleSystemEngine.get(), "view.particleAging");
    a.screenPreview      = leaf(visuals::containerKeepOpen::isAvailable(), "view.screenPreview");
    a.seekFreeze         = leaf(editor::graphics::isSeekFreezeHooked(), "view.seekFreeze");
    a.resourcePacks      = leaf(s.clientAvailable, "system.mountResourcePacks");
    a.packEmbedding      = leaf(s.clientAvailable, "system.activeResourcePacks");
    a.fmodCapture        = leaf(audioReady(), "audio.startCapture");
    a.memoryAudio        = leaf(playback::audio::isMemorySoundHooked(), "audio.playMemorySound");
    a.nativeSpatialAudio = leaf(false, "audio.nativeSpatialAudio");
    a.exportClock        = leaf(exporting::isOfflineRenderClockAvailable(), "render.exportClock");
    a.frameCapture       = leaf(renderer, "render.requestFrameCapture");
    a.offlineRender      = a.exportClock.available ? a.frameCapture : a.exportClock;
    a.asyncExport        = a.offlineRender;
    return a;
}
void runTasks(Context& c, bool shutdown) {
    std::deque<Context::Task> tasks;
    std::function<void()>     server;
    {
        std::lock_guard lock(c.mutex);
        tasks.swap(c.tasks);
        server       = std::move(c.serverDone);
        c.callbacks += tasks.size() + bool(server);
        if (server) c.serverPending = false;
    }
    if (server) {
        invokeSafe(server);
        std::lock_guard l(c.mutex);
        --c.callbacks;
    }
    for (auto& task : tasks) {
        TaskOutcome result;
        {
            std::lock_guard l(c.mutex);
            result = shutdown || !c.events                                                      ? TaskOutcome::Shutdown
                   : task.guard != c.session.guard || task.connection != c.session.connectionId ? TaskOutcome::Cancelled
                                                                                                : TaskOutcome::Executed;
        }
        if (result == TaskOutcome::Executed && !invokeSafe(task.run)) result = TaskOutcome::Rejected;
        invokeSafe(task.done, result);
        std::lock_guard l(c.mutex);
        --c.callbacks;
    }
}
} // namespace
void refresh(Context& c, bool newConnection, bool newDimension, bool forceProbe) {
    if (!c.onOwner()) return;
    exporting::flushPendingNativePauseMenu();
    auto         ci  = clientInstance();
    auto         old = client::sessionState(c);
    SessionState s;
    s.guard.generation = c.generation;
    auto* player       = local();
    auto* level        = player ? &player->getLevel() : nullptr;
    uint32_t topScene = 0;
    s.screenModelReady = !c.screenModel.expired();
    if (ci) {
        s.clientAvailable = true;
        s.inServer        = ci->getMinecraftGame_DEPRECATED().isInServer();
        s.leaveDone       = ci->isLeaveGameDone();
        s.loadingScreenVisible =
            ci->isShowingLoadingScreen() || ci->isShowingProgressScreen() || ci->isShowingWorldProgressScreen();
        s.readyToRender = ci->isReadyToRender();
        s.screenName    = ci->getTopScreenName();
        s.screenOpen    = !ci->isInWorldAndNotShowingAnyMenuScreens();
        topScene        = static_cast<uint32_t>(ci->getTopSceneType());
        s.onStartMenu   = (topScene & static_cast<uint32_t>(::ui::SceneType::StartMenuScene)) != 0;
        auto holder     = ci->getCurrentSceneStack();
        if (ISceneStack* stack = holder.get()) {
            s.startMenuOnStack  = stack->isOnSceneStack(::ui::SceneType::StartMenuScene);
            s.scheduledPopCount = stack->getScheduledPopCount();
        }
        if (c.worldsRoot.empty()) {
            auto const&     path = ci->getMinecraftGame_DEPRECATED().getFilePathManager()->mWorlds->value;
            std::lock_guard l(c.mutex);
            c.worldsRoot = std::filesystem::path(std::u8string_view(
                reinterpret_cast<char8_t const*>(path.data()), path.size()
            ));
        }
    }
    if (player) {
        s.playerAvailable        = true;
        s.inWorld                = true;
        s.guard.dimensionId      = compat::dimensionIdValue(player->getDimensionId());
        auto wait                = player->getEntityContext().tryGetComponent<LocalPlayerDimensionWaitComponent>();
        s.waitingForDimensionAck = wait && wait->mWaitingForServerDimensionChangeAcknowledgment;
        s.worldName              = level->getLevelData().mLevelName;
        s.levelId                = level->getLevelId();
        s.localActorId           = player->getOrCreateUniqueID().rawID;
        s.localRuntimeId         = player->getRuntimeID().rawID;
        s.localPlayerUuid        = std::bit_cast<UuidBytes>(player->getUuid());
        s.localIdentityTrusted   = s.localActorId && s.localRuntimeId && *s.localPlayerUuid != UuidBytes{};
        auto const rawPlayerType    = static_cast<int32_t>(player->getPlayerGameType());
        auto const worldDefaultType = static_cast<int32_t>(level->getDefaultGameType());
        s.gameType = core::replay::resolveLogicalObserverGameType({
            .leaseActive          = false,
            .identityMatches      = false,
            .rawNativeGameType    = rawPlayerType,
            .worldDefaultGameType = worldDefaultType,
        }).logicalGameType;
        s.localViewSampleRate    = 60;
        s.worldReady             = s.readyToRender && !s.waitingForDimensionAck && !s.loadingScreenVisible
                    && bool(player->getDimension().mChunkSource);
    }
    constexpr auto                                              kPopCooldown = std::chrono::milliseconds(500);
    static std::optional<std::chrono::steady_clock::time_point> lastReturnToStartPop;
    static std::optional<std::chrono::steady_clock::time_point> lastReturnToStartDeadline;
    if (auto& deadline = c.replayReturnToStartDeadline; deadline) {
        if (lastReturnToStartDeadline != deadline) {
            lastReturnToStartDeadline = deadline;
            lastReturnToStartPop.reset();
        }
        auto const now = std::chrono::steady_clock::now();
        bool const arrivedStart =
            !s.inWorld && s.leaveDone && !s.loadingScreenVisible && s.screenName == "start_screen";
        bool const isNormalWorld = s.inWorld && !s.levelId.empty() && !core::replay::isReplayWorldId(s.levelId);
        if (arrivedStart || now >= *deadline || isNormalWorld) {
            deadline.reset();
            lastReturnToStartPop.reset();
            lastReturnToStartDeadline.reset();
        } else if (ci && !s.inWorld && s.leaveDone && !s.loadingScreenVisible && s.screenName != "start_screen") {
            bool const isPlayOrOreUi =
                s.screenName == "play_screen" || s.screenName.starts_with("ui://")
                || (topScene
                    & (static_cast<uint32_t>(::ui::SceneType::PlayScreen)
                       | static_cast<uint32_t>(::ui::SceneType::OreUi)))
                       != 0;
            bool const popReady = !lastReturnToStartPop || (now - *lastReturnToStartPop) >= kPopCooldown;
            if (!s.onStartMenu && isPlayOrOreUi && popReady && s.startMenuOnStack && s.scheduledPopCount == 0) {
                auto         holder = ci->getCurrentSceneStack();
                ISceneStack* stack  = holder.get();
                if (stack && stack->popScreensBackTo(::ui::SceneType::StartMenuScene)) {
                    lastReturnToStartPop = now;
                    s.scheduledPopCount = stack->getScheduledPopCount();
                }
            }
        }
    } else if (lastReturnToStartPop || lastReturnToStartDeadline) {
        lastReturnToStartPop.reset();
        lastReturnToStartDeadline.reset();
    }
    s.networkReady = c.networkHandler != nullptr;
    if (auto presentation = c.presentation.load()) s.replayPreview = presentation->visibility.screenPreview;
    if (newConnection || (!old.connectionId && (s.inWorld || s.inServer))) s.connectionId = ++c.connection;
    else if (!old.inWorld || s.inWorld) s.connectionId = old.connectionId;
    bool change = newDimension || newConnection || level != c.levelIdentity
               || old.guard.dimensionId != s.guard.dimensionId || old.levelId != s.levelId;
    if (change) {
        restorePresentation(c);
        c.leases.clear();
        c.itemUse.clear();
        c.renderedFov.reset();
        c.levelIdentity = level;
        ++c.epoch;
    }
    if (level) s.guard.sessionId = c.epoch;
    if (change && c.transition.sessionId == old.guard.sessionId && s.guard.dimensionId == c.transition.targetDimensionId
        && level && !newConnection)
        c.transitionTargetSession = s.guard.sessionId;
    auto next           = probe(c, s);
    bool sessionChanged = change || hasSessionStateChanged(old, s);
    bool announce, recordFormClose;
    {
        std::lock_guard l(c.mutex);
        recordFormClose = c.captureMode == PacketCaptureMode::Recording && !change && ci && player
                       && old.screenName == "third_party_server_screen" && s.screenName != old.screenName;
        announce = forceProbe || sessionChanged || !c.caps.revision
                || next.fmodCapture.available != c.caps.fmodCapture.available
                || next.frameCapture.available != c.caps.frameCapture.available
                || next.worldLaunch.available != c.caps.worldLaunch.available
                || next.exportClock.available != c.caps.exportClock.available;
        next.revision = c.caps.revision + announce;
        c.session     = s;
        c.caps        = next;
        c.capBits     = capabilityBitsOf(c.caps);
    }
    if (recordFormClose) {
        // Local form responses have no server echo. ClientboundCloseScreen has an empty body.
        PacketView close{};
        close.connectionId = s.connectionId;
        close.packetId     = core::protocol::PacketIds::ClientboundCloseScreen;
        dispatchPacket(c, close, nullptr);
    }
    if (announce) emit(c, &Events::capabilitiesChanged, next);
    if (sessionChanged) emit(c, &Events::sessionChanged, s);
}
void pump(Context& c) {
    if (!c.onOwner()) return;
    refresh(c);
    runTasks(c, false);
    if (auto scene = c.sceneResult.exchange(-1); scene >= 0) sceneComplete(c, scene != 0);
    else pollFrames(c);
    (void)audio::drainReceipts(c);
}
bool beginTick(Context& c, TickSample& sample) {
    std::lock_guard l(c.mutex);
    sample.guard = c.session.guard;
    sample.offlineTick.reset();
    if (!c.events || !c.simulation.gateClientTicks) return true;
    if (!c.simulation.grantTick) return false;
    sample.offlineTick = std::exchange(c.simulation.grantTick, {});
    c.consumedGrant    = sample.offlineTick;
    return true;
}
void dispatchTick(Context& c, TickSample const& sample) {
    if (!c.onOwner() || client::sessionState(c).guard != sample.guard) return;
    if (auto value = c.presentation.load(); value && !value->visibility.pauseParticleAging) {
        auto  ci       = clientInstance();
        auto* renderer = ci ? ci->getLevelRenderer() : nullptr;
        if (renderer)
            if (auto systems = renderer->mParticleSystemEngine.get()) {
                systems->mLastTickTime      = std::chrono::steady_clock::now() - std::chrono::milliseconds(50);
                systems->mLastTickTimeValid = true;
                systems->tick(1.f, false);
            }
    }
    emit(c, &Events::tick, sample);
}
void dispatchPacket(Context& c, PacketView packet, void const* nativePacket) {
    {
        std::lock_guard l(c.mutex);
        if (c.captureMode == PacketCaptureMode::Off) return;
        if (c.captureMode == PacketCaptureMode::ReplayRequests
            && (packet.direction != PacketDirection::Outbound
                || packet.packetId != core::protocol::PacketIds::SubChunkRequestPacket))
            return;
        if (packet.connectionId && packet.connectionId != c.session.connectionId) return;
        packet.guard        = c.session.guard;
        packet.connectionId = c.session.connectionId;
    }
    packet.synthetic |= nativePacket && nativePacket == Context::syntheticPacket;
    emit(c, &Events::packet, packet);
}
template <typename Manager>
[[nodiscard]] auto* dimensionDefinitionMap(Manager& mgr) noexcept {
    if constexpr (requires { mgr.mDimensionDefinitionGroup->mDimensionDefinitions.get(); }) {
        return &mgr.mDimensionDefinitionGroup->mDimensionDefinitions.get();
    } else if constexpr (requires { mgr.mDimensionDefinitions.get().has_value(); }) {
        auto& group = mgr.mDimensionDefinitions.get();
        return group ? &group->mDimensionDefinitions.get() : nullptr;
    } else {
        return &mgr.mDimensionDefinitions->mDimensionDefinitions.get();
    }
}
Result<Ticket> teleportServer(
    Context&                    c,
    WorldGuard                  g,
    int32_t                     target,
    Vec3                        feet,
    float                       yaw,
    float                       pitch,
    std::function<void(Status)> done,
    std::optional<uint64_t>     expectedGen
) {
    if (auto e = check(c, g, __func__); e.code != ErrorCode::None) return e;
    if (!done || !finite(feet) || !std::isfinite(yaw) || !std::isfinite(pitch)) return invalid(__func__);
    auto const server = serverLevel();
    if (!server) return unavailable(__func__);
    auto                            id   = local()->getLevel().getLevelId();
    auto const* admittedLevel = &*server;
    auto                            uuid = local()->getUuid();
    std::optional<DimensionProfile> custom;
    if (target != g.dimensionId && target >= core::protocol::kFirstCustomDimensionId) {
        auto* definitions = dimensionDefinitionMap(local()->getLevel().getDimensionManager());
        if (!definitions) return unavailable(__func__);
        for (auto const& [name, d] : *definitions) {
            [&](auto const& def) {
                if constexpr (requires { def.mDimensionType; }) {
                    if (compat::dimensionIdValue(*def.mDimensionType) != target) return;
                    DimensionProfile profile;
                    profile.dimensionId   = target;
                    profile.name          = name;
                    profile.bounds.custom = true;
                    if constexpr (requires {
                                      def.mMinY;
                                      def.mHeightRange;
                                  }) {
                        profile.bounds.minY = def.mMinY;
                        profile.bounds.maxY = def.mMinY + def.mHeightRange;
                    } else {
                        profile.bounds.minY = def.mHeightMinimum;
                        profile.bounds.maxY = def.mHeightMaximum;
                    }
                    profile.generatorType = static_cast<int>(def.mGeneratorType);
                    custom                = std::move(profile);
                }
            }(d);
        }
        if (!custom) return unavailable(__func__);
    }
    auto ticket = c.ticket();
    struct Pending {
        Context&                    c;
        std::function<void(Status)> done;
        Status                      result;
        bool                        admitted{};
        ~Pending() {
            if (!admitted) return;
            std::lock_guard lock(c.mutex);
            if (!isOk(result)) observerPulse.reset();
            c.serverDone = [cb = std::move(done), s = std::move(result)] { cb(s); };
        }
    };
    auto state = std::make_shared<Pending>(
        Pending{c, std::move(done), error(ErrorCode::Cancelled, __func__, "Server work discarded")}
    );
    {
        std::lock_guard l(c.mutex);
        if (!c.events || c.serverPending) return busy(__func__);
        c.serverPending = true;
        state->admitted = true;
        observerPulse.reset();
        if (expectedGen && c.observerServerGeneration.load() == *expectedGen && c.session.guard == g
            && c.simulation.suppressServerSubTick) {
            observerPulse.guard = g;
            observerPulse.level = admittedLevel;
            observerPulse.ticks.allowAtLeast(2);
        }
    }
    try {
        ll::thread::ServerThreadExecutor::getDefault().execute([state, g, target, feet, yaw, pitch, id, uuid, custom, expectedGen, admittedLevel] {
            try {
                auto current = [&] {
                    std::lock_guard l(state->c.mutex);
                    return state->c.events && state->c.session.guard == g;
                };
                if (!current()) return;
                auto level = serverLevel();
                if (!level || level->getLevelId() != id || (expectedGen && &*level != admittedLevel)) return;
                auto* p = level->getPlayer(uuid);
                if (!p || compat::dimensionIdValue(p->getDimensionId()) != g.dimensionId) return;
                if (custom) {
                    auto status = prepareServerDimension(*level, *custom);
                    if (!isOk(status)) {
                        state->result = std::move(status);
                        return;
                    }
                }
                auto dim = level->getOrCreateDimension(compat::makeDimensionType(target)).lock();
                if (!dim || !current()) return;
                if (target != g.dimensionId)
                    if (auto const& publisher = p->mChunkPublisherView.get()) publisher->clearRegion();
                // Superseded observer work retains Pending's Cancelled result. Dimension transfers have no generation.
                if (expectedGen && state->c.observerServerGeneration.load(std::memory_order_acquire) != *expectedGen)
                    return;
                p->teleport(::Vec3{feet.x, feet.y, feet.z}, dim->getDimensionId(), ::Vec2{pitch, yaw});
                if (expectedGen) {
                    auto& c = state->c;
                    std::lock_guard lock(c.mutex);
                    if (!c.events || c.session.guard != g || c.observerServerGeneration.load() != *expectedGen) return;
                    if (observerPulse.level == &*level && observerPulse.guard == g && c.simulation.suppressServerSubTick)
                        observerPulse.ticks.allowAtLeast(2);
                }
                state->result = okStatus();
            } catch (...) {
                state->result = failed("teleportServer");
            }
        });
    } catch (...) {
        std::lock_guard l(c.mutex);
        state->admitted = false;
        c.serverPending = false;
        observerPulse.reset();
        return failed(__func__);
    }
    return ticket;
}
} // namespace native
namespace client {
namespace {
using namespace native;

class WindowsClientPacketDriver final : public game::IClientPacketCap {
    game::Context& mContext;

public:
    explicit WindowsClientPacketDriver(game::Context& context) : mContext(context) {}
    Status installEvents(Events) override;
    Status uninstallEvents() override;
    Status setPacketCaptureMode(PacketCaptureMode) override;
    LocalPlayerRemapResult remapLocalPlayerPacket(
        std::uint16_t, std::string_view, LocalPlayerRemapSpec const&, std::optional<std::uint32_t>
    ) override;
};

class WindowsClientSessionDriver final : public game::IClientSessionCap {
    game::Context& mContext;

public:
    explicit WindowsClientSessionDriver(game::Context& context) : mContext(context) {}
    Status setSimulationMode(SimulationMode const&) override;
    Result<Ticket> postToGameThread(WorldGuard, std::function<void()>, std::function<void(TaskOutcome)>) override;
    CapabilityBits capabilityBits() noexcept override;
    CapabilitySnapshot capabilities() override;
    SessionState sessionState() override;
    bool popTopScreenIfExpected(std::span<std::string_view const> names) override;
};

Status WindowsClientPacketDriver::installEvents(Events events) {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    {
        std::lock_guard l(c.mutex);
        if (c.events || c.callbacks || c.serverPending || c.offline || c.mixer || !c.captures.empty())
            return busy(__func__);
    }
    if (!events.tick || !events.update || !events.packet || !events.sessionChanged || !events.capabilitiesChanged
        || !events.dimensionPending || !events.localViewSample || !events.memorySound)
        return invalid(__func__);
    refresh(c, false, false, true);
    auto            slot = std::make_shared<const Events>(std::move(events));
    std::lock_guard l(c.mutex);
    c.events = std::move(slot);
    return okStatus();
}
Status WindowsClientPacketDriver::uninstallEvents() {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    c.replayReturnToStartDeadline.reset();
    std::shared_ptr<const Events> old;
    {
        std::lock_guard l(c.mutex);
        old           = std::move(c.events);
        c.captureMode = PacketCaptureMode::Off;
    }
    runTasks(c, true);
    {
        std::lock_guard l(c.mutex);
        if (c.callbacks || c.serverPending) return busy(__func__);
    }
    restorePresentation(c);
    c.leases.clear();
    c.itemUse.clear();
    return client::setSimulationMode(c, {});
}
Status WindowsClientPacketDriver::setPacketCaptureMode(PacketCaptureMode m) {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    if (m > PacketCaptureMode::ReplayRequests) return invalid(__func__);
    std::lock_guard l(c.mutex);
    c.captureMode = m;
    return okStatus();
}
Status WindowsClientSessionDriver::setSimulationMode(SimulationMode const& mode) {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    core::replay::SimulationModeTransition plan;
    {
        std::lock_guard l(c.mutex);
        plan = core::replay::planSimulationModeTransition(c.simulation, mode, std::nullopt, c.consumedGrant, true);
        if (plan.decision == core::replay::SimulationModeDecision::Invalid) return invalid(__func__);
        if (plan.decision == core::replay::SimulationModeDecision::Busy) return busy(__func__);
        c.simulation    = plan.nextMode;
        if (!c.simulation.suppressServerSubTick) observerPulse.reset();
        c.consumedGrant = plan.nextConsumedGrant;
    }
    if (plan.levelPausedChanged)
        if (auto* p = local()) p->getLevel().setSimPaused(mode.levelPaused);
    return okStatus();
}
Result<Ticket> WindowsClientSessionDriver::postToGameThread(
    WorldGuard g, std::function<void()> task, std::function<void(TaskOutcome)> completion
) {
    auto& c = mContext;
    if (!task || !completion) return invalid(__func__);
    std::lock_guard l(c.mutex);
    if (!c.events) return error(ErrorCode::Rejected, __func__, "Events detached");
    if (g != c.session.guard) return stale(__func__);
    if (c.tasks.size() >= 256) return busy(__func__);
    auto ticket = c.ticket();
    c.tasks.push_back({g, c.session.connectionId, std::move(task), std::move(completion)});
    return ticket;
}
CapabilityBits WindowsClientSessionDriver::capabilityBits() noexcept {
    auto& c = mContext;
    std::lock_guard l(c.mutex);
    return c.capBits;
}
CapabilitySnapshot WindowsClientSessionDriver::capabilities() {
    auto& c = mContext;
    std::lock_guard l(c.mutex);
    return c.caps;
}
SessionState WindowsClientSessionDriver::sessionState() {
    auto& c = mContext;
    std::lock_guard l(c.mutex);
    return c.session;
}
bool WindowsClientSessionDriver::popTopScreenIfExpected(std::span<std::string_view const> names) {
    if (!mContext.onOwner() || names.empty()) return false;
    auto ci = clientInstance();
    if (!ci) return false;
    auto const name = ci->getTopScreenName();
    if (std::find(names.begin(), names.end(), name) == names.end()) return false;
    auto         holder = ci->getCurrentSceneStack();
    ISceneStack* stack  = holder.get();
    if (!stack || stack->getScheduledPopCount() > 0) return false;
    stack->schedulePopScreenWithExpectedNames(std::vector<std::string>{name});
    return true;
}
} // namespace
} // namespace client
} // namespace playback::game

namespace playback::platform::windows::mc::detail {
game::LocalPlayerRemapResult remapNativeLocalPlayerPacket(
    game::Context&                    ctx,
    uint16_t                          packetId,
    std::string_view                  payload,
    game::LocalPlayerRemapSpec const& spec,
    std::optional<uint32_t>           serializationMode
);
} // namespace playback::platform::windows::mc::detail

namespace playback::game::client {
namespace {
LocalPlayerRemapResult WindowsClientPacketDriver::remapLocalPlayerPacket(
    std::uint16_t               packetId,
    std::string_view            payload,
    LocalPlayerRemapSpec const& spec,
    std::optional<std::uint32_t> serializationMode
) {
    return platform::windows::mc::detail::remapNativeLocalPlayerPacket(mContext, packetId, payload, spec, serializationMode);
}
} // namespace
} // namespace playback::game::client

namespace playback::platform::windows::drivers {
std::unique_ptr<game::IClientSessionCap> makeClientSessionDriver(game::Context& c) {
    return std::make_unique<game::client::WindowsClientSessionDriver>(c);
}
std::unique_ptr<game::IClientPacketCap> makeClientPacketDriver(game::Context& c) {
    return std::make_unique<game::client::WindowsClientPacketDriver>(c);
}
} // namespace playback::platform::windows::drivers
