#include "RecordHooksInternal.h"
#include "Recorder.h"

#include "playback/game/compat/SdkCompat.h"
#include "playback/ports/PlatformHost.h"
#include "playback/replay/WindowsReplayHookBridge.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/renderer/game/GameRenderer.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/network/Packet.h"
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
    bool moveIsolation{};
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
    auto* replayBridge = tryActiveReplayHookBridge();
    return replayBridge && replayBridge->isIsolatingReplayWorld() && !replayBridge->isInjectingPacket(packet);
}

} // namespace

float latestRenderedFov() noexcept { return gRenderedFov.load(std::memory_order_relaxed); }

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
        return state.moveIsolation && state.renderedFov && state.localViewFrame && state.hudHandlersInstalled();
    };
    auto noneInstalled = [&] {
        return !state.moveIsolation && !state.renderedFov && !state.localViewFrame && state.hudHandlersRemoved();
    };
    auto installMoveIsolation = [&] {
        if (!state.moveIsolation) state.moveIsolation = game::compat::hookClientMoveIsolation(true);
        return state.moveIsolation;
    };
    auto installAll = [&] {
        return installMoveIsolation() && installHookFlag<PlaybackRenderedFovHook>(state.renderedFov)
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
        if (state.moveIsolation && game::compat::hookClientMoveIsolation(false)) state.moveIsolation = false;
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
