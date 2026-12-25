#pragma once

#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/replay/ReplayScreenEffectPolicy.h"
#include "playback/game/PlatformHost.h"
#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/PersistentWorldCap.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/game/caps/WorldTypes.h"
#include "playback/platform/android/abi/Version.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace playback::state {
class EditorContext;
}

namespace playback::platform::android::mc {
// Bound once during runtime construction, before camera hooks can run.
inline std::optional<keyframe::CameraRenderState> (*readCameraOverride)(AndroidGameRuntime const&){};

[[nodiscard]] inline bool isSeekDisplayFrozen() noexcept {
    return AndroidGameRuntime::instance().isSeekDisplayFrozen();
}
bool dispatchClientTick(game::Context&, game::TickSample const&);
void dispatchClientUpdate(game::Context&, game::ClientUpdateSample const&);
void dispatchPacket(game::Context&, game::PacketView const&);
void dispatchSessionChanged(game::Context&, game::SessionState const&);
void dispatchMemorySound(game::Context&, game::MemorySoundEvent const&);
void dispatchDimensionTransitionPending(game::Context&, std::int32_t);
void dispatchLocalViewFrame(game::Context&, float);
} // namespace playback::platform::android::mc

namespace playback::game {
namespace mc  = platform::android::mc;
using Runtime = platform::android::AndroidGameRuntime;
template <class T>
struct TeleportSignature;
template <class C, class Request, class Response>
struct TeleportSignature<void (C::*)(Request, std::function<void(Response)>)> {
    using Argument = Request;
    using Callback = std::function<void(Response)>;
    using Outcome  = decltype(Response::status);
};
using Teleport = TeleportSignature<decltype(&Runtime::requestDimensionTeleport)>;
inline Runtime& runtime() { return Runtime::instance(); }
using platform::android::abi::Version;
inline Error failure(ErrorCode code, std::string primitive, std::string reason) {
    return makeError(code, Version, std::move(primitive), std::move(reason));
}
inline Error unavailable(std::string primitive, std::string reason = "Native binding unavailable") {
    return failure(ErrorCode::Unavailable, std::move(primitive), std::move(reason));
}
inline std::uint64_t nextGeneration() {
    static std::atomic_uint64_t counter{1};
    return counter.fetch_add(1);
}
struct CallbackFence {
    std::mutex              mutex;
    std::condition_variable idle;
    Context*                owner{};
    unsigned                active{};
};
struct CallbackLease {
    std::shared_ptr<CallbackFence>            fence;
    Context*                                  owner{};
    inline static thread_local CallbackLease* current{};
    CallbackLease*                            previous{current};
    explicit CallbackLease(std::shared_ptr<CallbackFence> f) : fence(std::move(f)) {
        std::lock_guard lock(fence->mutex);
        owner = fence->owner;
        if (owner) ++fence->active;
        current = this;
    }
    CallbackLease(CallbackLease const&) = delete;
    ~CallbackLease() {
        current = previous;
        std::lock_guard lock(fence->mutex);
        if (owner && !--fence->active) fence->idle.notify_all();
    }
    static bool inside(CallbackFence* f) {
        for (auto* i = current; i; i = i->previous)
            if (i->fence.get() == f) return true;
        return false;
    }
};
struct CaptureWork {
    WorldGuard                               guard;
    FrameCaptureRequest                      request;
    std::function<void(FrameCaptureReceipt)> done;
    bool                                     submitted{};
};
struct RenderWork {
    Ticket                             id;
    RenderSample                       sample;
    std::function<void(RenderReceipt)> done;
};
struct NativeSession {
    std::mutex                        mutex;
    LaunchStatus                      launch;
    DimensionStatus                   dimension;
    std::shared_ptr<std::atomic_bool> cancelled;
};
struct AudioState;
struct WorldObservations {
    uint64_t session{};
    std::optional<std::string> definitions;
    std::optional<int32_t> time;
    bool daylightCycle{true}, weatherCycle{true};
    std::map<uint32_t, Packet> inventory;
    std::optional<Packet> hotbar;
    core::protocol::ActorEquipmentCache equipment;
    std::unordered_map<uint64_t, core::replay::HeldMapBackfillTracker> heldMaps;
    // Session-scoped deltas by runtime ID; never cache a whole flags word for HUD writes.
    std::map<uint64_t, core::protocol::ActorAir> air;
};
struct Context {
    std::uint64_t const                                  generation{nextGeneration()};
    std::atomic_uint64_t                                 sequence{1}, revision{}, clientTick{};
    Ticket                                               ticket() { return {generation, sequence.fetch_add(1)}; }
    std::mutex                                           mutex, preferences, audioMutex;
    state::EditorContext*                                editorContext{};
    std::string                                          lastCapabilitiesLogKey;
    std::shared_ptr<CallbackFence>                       fence{std::make_shared<CallbackFence>()};
    std::shared_ptr<Events>                              events;
    WorldObservations                                    observed;
    SessionState                                         session;
    SimulationMode                                       simulation;
    core::replay::EntityPoseSampler                      entityPoseSampler{};
    std::optional<bool>                                  seekPending; // Unset until the replay owner publishes under mutex.
    std::shared_ptr<std::atomic_bool>                    observerCancel;
    std::function<void(Status)>                          observerDone;
    PacketCaptureMode                                    mode{};
    std::map<uint64_t, std::function<void(TaskOutcome)>> tasks;
    std::shared_ptr<NativeSession>                       progress{std::make_shared<NativeSession>()};
    std::optional<std::chrono::steady_clock::time_point> returnToStartScreenDeadline;
    std::optional<uint64_t>                              claimedGrant, consumedGrant;
    std::atomic<void*>                                   level{}, networkHandler{};
    std::atomic<void*>                                   clientInstance{};
    std::atomic_uint64_t                                 levelSession{};
    std::map<uint64_t, std::pair<ColumnLease, std::shared_ptr<void>>> leases;
    std::optional<WorldGuard>                                         presentationGuard;
    ClearCameraMode                                                   restorePendingMode{ClearCameraMode::ParkAtPose};
    Presentation                                                      presentation;
    std::optional<WorldSample>                                        baseline;
    bool                                                              baselineHud{}, baselinePreview{};
    InputAuthorityState                                               input;
    std::optional<OfflineRenderSettings>                              offline;
    WorldGuard                                                        renderGuard;
    std::map<uint64_t, CaptureWork>                                   captures;
    std::optional<RenderWork>                                         step;
    unsigned                                                          renderCallbacks{};
    bool                                                              firstFrame{}, restoreClock{};
    bool                                                              ownsSceneHook{};
    std::shared_ptr<AudioState>                                       audio;
    std::unique_ptr<IPlatformHost>                                    platformHost;
    Context() { fence->owner = this; }
};
bool columnStateReady(Runtime const&);
core::protocol::ActorSpawnIds resolveEquipmentRemoval(Context&, WorldGuard, std::string_view payload);
bool itemRegistryReady(Runtime const&);
bool definitionInsertReady(Runtime const&);
bool registrationAnchorsReady(Runtime const&);
inline WorldGuard currentGuard(Context& c) {
    return {c.generation, runtime().worldSessionId(), runtime().readLocalDimensionId()};
}
template <class T = std::monostate, class F>
Result<T> onGameThread(Context& c, char const* name, std::optional<WorldGuard> g, F&& fn) {
    auto& rt = runtime();
    if (!rt.isInitialized() || rt.isStopping()) return unavailable(name, "Runtime inactive");
    if (!rt.isOnGameThread()) return failure(ErrorCode::WrongThread, name, "Game thread required");
    if (g && currentGuard(c) != *g) return failure(ErrorCode::StaleSession, name, "World changed");
    if (g && (!g->sessionId || !rt.isInWorld())) return unavailable(name, "No active Level");
    return fn(rt);
}
std::filesystem::path modDirectory();
void                  setModDirectory(std::filesystem::path path);
void                  publishLevel(void*, void*, uint64_t);
bool                  audioCaptureAvailable();
bool                  memoryAudioAvailable();
bool                  spatialAudioAvailable();
void                  restorePresentation(Context&, bool dimensionChangeOnly = false);
void                  retryPendingPresentation(Context&);
void                  completeNativeScene(Context&);
} // namespace playback::game

namespace playback::platform::android::drivers {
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
} // namespace playback::platform::android::drivers
