#include "RecordHooksInternal.h"
#include "Recorder.h"

#include "playback/generated/SdkExports.h"
#include "playback/ports/PlatformHost.h"
#include "playback/replay/ReplaySession.h"

#include "ll/api/memory/Hook.h"

#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
#include "mc/client/network/ClientNetworkHandler.h"
#endif
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/renderer/game/GameRenderer.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/network/Packet.h"
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
#include "mc/network/packet/CorrectPlayerMovePredictionPacket.h"
#include "mc/network/packet/MovePlayerPacket.h"
#endif
#include "mc/network/packet/InventoryContentPacket.h"
#include "mc/network/packet/InventorySlotPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/PlayerHotbarPacket.h"

#include <atomic>
#include <memory>
#include <utility>

namespace playback::record {
using namespace playback::replay;

namespace {

struct ClientViewHookState {
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
    bool correctPlayerMovePrediction{};
    bool movePlayer{};
#endif
    bool renderedFov{};
    bool localViewFrame{};
    bool inventorySlot{};
    bool inventoryContent{};
    bool playerHotbar{};
    bool mobEquipment{};

    [[nodiscard]] bool hudHandlersInstalled() const {
        return inventorySlot && inventoryContent && playerHotbar && mobEquipment;
    }

    [[nodiscard]] bool hudHandlersRemoved() const {
        return !inventorySlot && !inventoryContent && !playerHotbar && !mobEquipment;
    }
};

ClientViewHookState& clientViewHookState() {
    static ClientViewHookState state;
    return state;
}

std::atomic<float> gRenderedFov{0.0f};

// The replay world's own server keeps resyncing the observer's inventory, which overwrites the HUD the replay shows.
// Only recorded (injected) inventory packets may reach the observer while the replay world is isolated.
bool dropLocalHudPacket(Packet const* packet) {
    auto& replaySession = replay::ReplaySession::getInstance();
    return replaySession.isIsolatingReplayWorld() && !replaySession.isInjectingPacket(packet);
}

} // namespace

float latestRenderedFov() noexcept { return gRenderedFov.load(std::memory_order_relaxed); }

#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
// The integrated server runs an empty void world without recorded terrain or movement inputs, so its movement
// reconciliation packets inject DynamicRenderOffsetComponent onto the observer and push the first-person camera into
// nearby blocks.
LL_TYPE_INSTANCE_HOOK(
    PlaybackCorrectPlayerMovePredictionHook,
    ll::memory::HookPriority::Normal,
    ClientNetworkHandler,
    &ClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&                 source,
    CorrectPlayerMovePredictionPacket const& packet
) {
    auto& replaySession = replay::ReplaySession::getInstance();
    if (replaySession.isIsolatingReplayWorld() && !replaySession.isInjectingPacket(&packet)) return;
    origin(source, packet);
}

// Once the replay world is joined, any non-injected MovePlayerPacket outside a dimension transition comes from the
// integrated server (e.g. echoing syncObserverServerPosition at server eye offset) and must not snap the observer.
LL_TYPE_INSTANCE_HOOK(
    PlaybackMovePlayerHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const& source,
    MovePlayerPacket const&  packet
) {
    auto& replaySession = replay::ReplaySession::getInstance();
    if (replaySession.isIsolatingReplayWorld() && replaySession.hasJoinedReplayWorld()
        && !replaySession.isDimensionTransitionPending() && !replaySession.isInjectingPacket(&packet)) {
        return;
    }
    origin(source, packet);
}
#endif

LL_TYPE_INSTANCE_HOOK(
    PlaybackInventorySlotHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&   source,
    InventorySlotPacket const& packet
) {
    if (dropLocalHudPacket(&packet)) return;
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackInventoryContentHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&      source,
    InventoryContentPacket const& packet
) {
    if (dropLocalHudPacket(&packet)) return;
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackPlayerHotbarHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&  source,
    PlayerHotbarPacket const& packet
) {
    if (dropLocalHudPacket(&packet)) return;
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackMobEquipmentHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&            source,
    std::shared_ptr<MobEquipmentPacket> packet // NOLINT
) {
    if (packet && dropLocalHudPacket(packet.get())) return;
    origin(source, std::move(packet));
}

// The renderer smooths the FOV per frame (option FOV times the sprint/potion modifier); the final value is what replays
// need. Highest priority runs outer to mod FOV hooks so the stored value captures their final adjustments.
LL_TYPE_INSTANCE_HOOK(
    PlaybackRenderedFovHook,
    ll::memory::HookPriority::Highest,
    LevelRendererPlayer,
    &LevelRendererPlayer::getFov,
    float,
    float amount,
    bool  enableVariableFov
) {
    float const fov = origin(amount, enableVariableFov);
    if (enableVariableFov) gRenderedFov.store(fov, std::memory_order_relaxed);
    return fov;
}

// The local player turns its view once per frame (input is applied while rendering) but moves once per tick.
LL_TYPE_INSTANCE_HOOK(
    PlaybackLocalViewFrameHook,
    ll::memory::HookPriority::Normal,
    GameRenderer,
    &GameRenderer::renderCurrentFrame,
    void,
    float partialTick
) {
    origin(partialTick);
    Recorder::getInstance().recordLocalViewFrame(partialTick);
}

namespace detail {

bool hookClientView(bool enable) {
    auto& state = clientViewHookState();

    auto allInstalled = [&] {
        return
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
            state.correctPlayerMovePrediction && state.movePlayer &&
#endif
            state.renderedFov && state.localViewFrame && state.hudHandlersInstalled();
    };
    auto noneInstalled = [&] {
        return
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
            !state.correctPlayerMovePrediction && !state.movePlayer &&
#endif
            !state.renderedFov && !state.localViewFrame && state.hudHandlersRemoved();
    };
    auto installAll = [&] {
        return
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
            installHookFlag<PlaybackCorrectPlayerMovePredictionHook>(state.correctPlayerMovePrediction)
            && installHookFlag<PlaybackMovePlayerHook>(state.movePlayer) &&
#endif
            installHookFlag<PlaybackRenderedFovHook>(state.renderedFov)
            && installHookFlag<PlaybackLocalViewFrameHook>(state.localViewFrame)
            && installHookFlag<PlaybackInventorySlotHook>(state.inventorySlot)
            && installHookFlag<PlaybackInventoryContentHook>(state.inventoryContent)
            && installHookFlag<PlaybackPlayerHotbarHook>(state.playerHotbar)
            && installHookFlag<PlaybackMobEquipmentHook>(state.mobEquipment);
    };
    auto removeAll = [&] {
        removeHookFlag<PlaybackMobEquipmentHook>(state.mobEquipment);
        removeHookFlag<PlaybackPlayerHotbarHook>(state.playerHotbar);
        removeHookFlag<PlaybackInventoryContentHook>(state.inventoryContent);
        removeHookFlag<PlaybackInventorySlotHook>(state.inventorySlot);
        removeHookFlag<PlaybackLocalViewFrameHook>(state.localViewFrame);
        removeHookFlag<PlaybackRenderedFovHook>(state.renderedFov);
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
        removeHookFlag<PlaybackMovePlayerHook>(state.movePlayer);
        removeHookFlag<PlaybackCorrectPlayerMovePredictionHook>(state.correctPlayerMovePrediction);
#endif
        return noneInstalled();
    };

    if (enable) {
        if (allInstalled()) return true;
        if (!installAll()) {
            bool removed = removeAll();
            ports::logError(
                "Unable to install client view hooks (renderedFov={}, localViewFrame={}, hudHandlers={}, "
                "rollback={})",
                state.renderedFov,
                state.localViewFrame,
                state.hudHandlersInstalled(),
                removed
            );
            return false;
        }
        return true;
    }

    if (!removeAll()) {
        bool restored = installAll();
        ports::logError(
            "Unable to remove all client view hooks; runtime restoration={} (renderedFov={}, "
            "localViewFrame={}, hudHandlers={})",
            restored,
            state.renderedFov,
            state.localViewFrame,
            state.hudHandlersInstalled()
        );
        return false;
    }
    return true;
}

} // namespace detail
} // namespace playback::record
