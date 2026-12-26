#pragma once
// Parse SDK callbacks before the shared Packet alias enters playback::game.
#include "playback/platform/windows/game/compat/SdkCompat.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/game/PlatformHost.h"
#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/PersistentWorldCap.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/game/caps/WorldTypes.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/DimensionCompat.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

class MinecraftScreenModel;
class LegacyClientNetworkHandler;
class LevelChunk;
class PackSource;
class StartGamePacket;
class ItemRegistryPacket;
class ResourcePacksInfoPacket;
class ResourcePackStackPacket;
namespace playback {
class Playback;
namespace core::recording { class Recorder; }
namespace state {
class EditorContext;
namespace recording { class RecordingViewModel; }
namespace editor { class EditorViewModel; }
}
namespace editor::ui { class EditorRootView; }
}
namespace playback::editor::graphics {
class ImGuiRenderer;
}
namespace playback::platform::windows {
class WindowsFmodGainStage;
}
namespace playback::game {
struct MixerCapture;
struct ReplayPackPackets {
    std::shared_ptr<ResourcePacksInfoPacket const> info;
    std::shared_ptr<ResourcePackStackPacket const> stack;
};

struct ReplayLaunchConfig {
    std::mutex mutex;
    uint64_t   generation{0};
    bool       active{false};
    bool       serverPacksEnabled{false};
    bool       customBlocksApplied{false};
    bool       recordedItemRegistry{false}; // Remains set after the pending bytes are consumed.
    std::string startGameBytes;
    std::shared_ptr<StartGamePacket const> startGame;
    std::string itemRegistryBytes;
    std::string resourcePacksInfoBytes;
    std::string resourcePackStackBytes;
    // Publish both packets together so handshake readers never mix launches or take mutex.
    std::atomic<std::shared_ptr<ReplayPackPackets const>> packPackets;
    std::vector<std::string> cachedPackKeys;
};

struct Context {
    explicit Context(uint64_t id) : generation(id) { session.guard.generation = id; }
    std::unique_ptr<IPlatformHost> platformHost;
    const uint64_t                generation;
    std::atomic_uint64_t          sequence{};
    Ticket                        ticket() { return {generation, ++sequence}; }
    std::thread::id               owner{std::this_thread::get_id()};
    bool                          onOwner() const { return owner == std::this_thread::get_id(); }
    std::mutex                    mutex;
    core::replay::EntityPoseSampler entityPoseSampler{};
    std::shared_ptr<const Events> events;
    SessionState                  session;
    CapabilitySnapshot            caps;
    CapabilityBits                capBits{};
    uint64_t                      epoch{}, connection{}, callbacks{};
    void const*                   levelIdentity{};
    PacketCaptureMode             captureMode{};
    SimulationMode                simulation;
    std::optional<uint64_t>       consumedGrant;
    struct Task {
        WorldGuard                       guard;
        uint64_t                         connection;
        std::function<void()>            run;
        std::function<void(TaskOutcome)> done;
    };
    std::deque<Task>                                                        tasks;
    bool                                                                    serverPending{};
    std::function<void()>                                                   serverDone;
    std::weak_ptr<MinecraftScreenModel>                                     screenModel;
    LegacyClientNetworkHandler*                                             networkHandler{};
    inline static thread_local void const*                                  syntheticPacket{};
    LaunchStatus                                                            launch;
    ReplayLaunchConfig                                                      replayLaunch;
    std::optional<std::chrono::steady_clock::time_point>                    replayReturnToStartDeadline;
    DimensionStatus                                                         transition;
    uint64_t                                                                transitionTargetSession{};
    std::filesystem::path                                                   worldsRoot;
    std::vector<PackSource*>                                                mounted;
    std::map<uint64_t, std::pair<ColumnLease, std::shared_ptr<LevelChunk>>> leases;
    std::map<int64_t, std::pair<void const*, int>>                          itemUse;
    struct Baseline {
        WorldGuard           guard;
        int                  perspective;
        bool                 hud;
        int                  time;
        std::array<float, 3> weather;
    };
    std::optional<Baseline>                          baseline;
    std::function<void(LocalPlayer&)>                undoMirror;
    std::function<void()>                            undoCamera;
    std::atomic_uint64_t                             observerServerGeneration{0};
    std::atomic<std::shared_ptr<const Presentation>> presentation;
    InputAuthorityState                              input;
    std::map<uint32_t, bool>                         ownedPointers;
    uint64_t                                         frameIndex{};
    std::optional<float>                             renderedFov;
    editor::graphics::ImGuiRenderer*                 renderer{};
    // Borrowed on the game owner only. The renderer fences its own borrows under its frame lock.
    core::recording::Recorder* recorder{};
    state::EditorContext* editorContext{};
    state::recording::RecordingViewModel* recordingDialog{};
    editor::ui::EditorRootView* editorRoot{};
    struct Capture {
        Ticket                                   ticket;
        WorldGuard                               guard;
        FrameCaptureRequest                      request;
        std::function<void(FrameCaptureReceipt)> done;
        bool                                     armed{};
    };
    struct Step {
        Ticket                             ticket;
        RenderSample                       sample;
        exporting::OfflineRenderClockToken clock;
        std::function<void(RenderReceipt)> done;
    };
    std::map<uint64_t, Capture> captures;
    struct Thumbnail {
        std::mutex                         mutex;
        std::optional<FrameCaptureReceipt> result;
    };
    std::shared_ptr<Thumbnail>                               thumbnail;
    std::optional<Step>                                      step;
    std::atomic_int                                          sceneResult{-1};
    std::optional<OfflineRenderSettings>                     offline;
    WorldGuard                                               renderGuard;
    std::function<void()>                                    restoreRender;
    bool                                                     tapOpen{}, ending{}, audioDispatch{};
    std::optional<uint32_t>                                  alphaKey;
    uint32_t                                                 renderCallbacks{};
    AudioListenerData                                        listener;
    std::function<bool()>                                    restoreListener;
    std::shared_ptr<MixerCapture>                            mixer;
    std::shared_ptr<platform::windows::WindowsFmodGainStage> gain;
    std::array<std::vector<uint8_t>, 8>                      sounds;
    uint8_t                                                  nextSound{};
};
namespace native {
inline Error error(ErrorCode code, char const* fn, std::string why) {
    return makeError(code, system::gameVersion(activeContext()), fn, std::move(why));
}
inline Error busy(char const* fn) { return error(ErrorCode::Busy, fn, "Native operation pending"); }
inline Error invalid(char const* fn) { return error(ErrorCode::InvalidArgument, fn, "Invalid argument"); }
inline Error unavailable(char const* fn) {
    return error(ErrorCode::Unavailable, fn, "Native prerequisite unavailable");
}
inline Error        wrongThread(char const* fn) { return error(ErrorCode::WrongThread, fn, "Game thread required"); }
inline Error        failed(char const* fn) { return error(ErrorCode::Failed, fn, "Native operation failed"); }
inline Error        stale(char const* fn) { return error(ErrorCode::StaleSession, fn, "World changed"); }
inline bool         finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
inline LocalPlayer* local() {
    auto ci = clientInstance();
    return ci ? ci->getLocalPlayer() : nullptr;
}
inline Error check(Context& c, WorldGuard g, char const* fn) {
    if (!c.onOwner()) return wrongThread(fn);
    if (!g.sessionId || client::sessionState(c).guard != g) return stale(fn);
    auto* p = local();
    if (!p) return busy(fn);
    if (compat::dimensionIdValue(p->getDimensionId()) != g.dimensionId || &p->getLevel() != c.levelIdentity)
        return stale(fn);
    return {};
}
template <class F, class... A>
bool invokeSafe(F&& f, A&&... a) noexcept {
    try {
        f(std::forward<A>(a)...);
        return true;
    } catch (...) {
        return false;
    }
}
template <class M, class V>
void emit(Context& c, M member, V const& v) {
    std::shared_ptr<const Events> slot;
    {
        std::lock_guard l(c.mutex);
        slot = c.events;
        if (!slot || !((*slot).*member)) return;
        ++c.callbacks;
    }
    invokeSafe((*slot).*member, v);
    std::lock_guard l(c.mutex);
    --c.callbacks;
}
void refresh(Context&, bool newConnection = false, bool newDimension = false, bool forceProbe = false);
void pump(Context&);
// Called by the native tick gate before entering the client tick. A rejected tick has no event.
bool           beginTick(Context&, TickSample&);
void           dispatchTick(Context&, TickSample const&);
void           dispatchPacket(Context&, PacketView, void const* nativePacket);
bool           ownsPointer(Context&, uint32_t id, float x, float y, bool down, bool released);
void           sceneComplete(Context&, bool submitted);
void           pollFrames(Context&);
void           restorePresentation(Context&);
bool           audioReady();
bool           dimensionBindings();
Status         prepareServerDimension(Level&, DimensionProfile const&);
Result<Ticket> teleportServer(
    Context&, WorldGuard, int32_t, Vec3, float, float, std::function<void(Status)>, std::optional<uint64_t> = {}
);
} // namespace native
} // namespace playback::game

namespace playback::platform::windows::mc {
Playback& activePlayback();
bool advanceShutdown();
void bindEditor(game::Context&, core::recording::Recorder&, state::EditorContext&,
                state::recording::RecordingViewModel&, state::editor::EditorViewModel&,
                playback::editor::ui::EditorRootView&);
void unbindEditor(game::Context&);
inline core::recording::Recorder* activeRecorder() {
    auto& c = game::activeContext();
    return c.onOwner() ? c.recorder : nullptr;
}

inline game::SimulationMode simulationMode() {
    auto& c = game::activeContext();
    std::lock_guard lock(c.mutex);
    return c.simulation;
}
inline game::PacketCaptureMode captureMode() {
    auto& c = game::activeContext();
    std::lock_guard lock(c.mutex);
    return c.captureMode;
}
inline bool isolate(void const* packet) {
    return packet != game::Context::syntheticPacket && simulationMode().isolated;
}
inline void dispatchMemorySound(game::MemorySoundEvent event) {
    auto& c = game::activeContext();
    {
        std::lock_guard lock(c.mutex);
        if (c.captureMode != game::PacketCaptureMode::Recording) return;
        event.guard = c.session.guard;
    }
    game::native::emit(c, &game::Events::memorySound, event);
}
inline void dispatchClientUpdate(game::Context& c, game::ClientUpdateSample const& sample) {
    if (!c.onOwner()) return;
    game::native::emit(c, &game::Events::update, sample);
    advanceShutdown();
}
} // namespace playback::platform::windows::mc

namespace playback::platform::windows::drivers {
[[nodiscard]] std::unique_ptr<game::IClientSessionCap> makeClientSessionDriver(game::Context&);
[[nodiscard]] std::unique_ptr<game::IClientPacketCap> makeClientPacketDriver(game::Context&);
[[nodiscard]] std::unique_ptr<game::IWorldSessionCap> makeWorldSessionDriver(game::Context&);
[[nodiscard]] std::unique_ptr<game::IWorldPacketCap> makeWorldPacketDriver(game::Context&);
[[nodiscard]] std::unique_ptr<game::IActorAccessCap> makeWorldActorDriver(game::Context&);
[[nodiscard]] std::unique_ptr<game::ITerrainAccessCap> makeWorldTerrainDriver(game::Context&);
[[nodiscard]] std::unique_ptr<game::IPersistentWorldCap> makeWorldPersistentDriver(game::Context&);
[[nodiscard]] std::unique_ptr<game::ICameraPresentationCap> makeViewDriver(game::Context&);
[[nodiscard]] std::unique_ptr<game::IRenderCap> makeRenderDriver(game::Context&);
[[nodiscard]] std::unique_ptr<game::IAudioCap> makeAudioDriver(game::Context&);
} // namespace playback::platform::windows::drivers
