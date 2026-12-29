#include "WindowsRecordingHooksInternal.h"

#include "playback/core/protocol/PacketLifecycle.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/utils/Log.h"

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

#include <cstdint>
#include <memory>
#include <utility>

namespace playback::platform::windows::mc {
core::protocol::ReplayPacketIsolationContext replayIsolationContext(::Packet const&, game::SimulationMode const&);
}

namespace playback::platform::windows::recording {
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

// The replay world's own server keeps resyncing the observer's inventory, which overwrites the HUD the replay shows.
// Only recorded (injected) inventory packets may reach the observer while the replay world is isolated.
bool dropLocalHudPacket(::Packet const& packet) {
    auto const context = mc::replayIsolationContext(packet, mc::simulationMode());
    auto const id      = static_cast<uint16_t>(packet.getId());
    return core::protocol::decideReplayPacketIsolation(context, id) == core::protocol::ReplayPacketIsolation::Drop;
}

} // namespace

LL_TYPE_INSTANCE_HOOK(
    WindowsPlaybackInventorySlotHook,
    ll::memory::HookPriority::High,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&   source,
    InventorySlotPacket const& packet
) {
    if (dropLocalHudPacket(packet)) return;
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    WindowsPlaybackInventoryContentHook,
    ll::memory::HookPriority::High,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&      source,
    InventoryContentPacket const& packet
) {
    if (dropLocalHudPacket(packet)) return;
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    WindowsPlaybackPlayerHotbarHook,
    ll::memory::HookPriority::High,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&  source,
    PlayerHotbarPacket const& packet
) {
    if (dropLocalHudPacket(packet)) return;
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    WindowsPlaybackMobEquipmentHook,
    ll::memory::HookPriority::High,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&            source,
    std::shared_ptr<MobEquipmentPacket> packet // NOLINT
) {
    if (packet && dropLocalHudPacket(*packet)) return;
    origin(source, std::move(packet));
}

// Highest priority runs outside mod FOV hooks so the sampler sees their final adjustments.
LL_TYPE_INSTANCE_HOOK(
    WindowsPlaybackRenderedFovHook,
    ll::memory::HookPriority::Highest,
    LevelRendererPlayer,
    &LevelRendererPlayer::getFov,
    float,
    float amount,
    bool  enableVariableFov
) {
    float const fov = origin(amount, enableVariableFov);
    auto& c = game::activeContext();
    if (enableVariableFov && c.onOwner() && std::isfinite(fov) && fov > 0.f && fov < 180.f) c.renderedFov = fov;
    return fov;
}

// The local player turns its view once per frame (input is applied while rendering) but moves once per tick.
LL_TYPE_INSTANCE_HOOK(
    WindowsPlaybackLocalViewFrameHook,
    ll::memory::HookPriority::Normal,
    GameRenderer,
    &GameRenderer::renderCurrentFrame,
    void,
    float partialTick
) {
    origin(partialTick);
    auto& c = game::activeContext();
    if (c.onOwner()) game::native::emit(c, &game::Events::localViewSample, partialTick);
    // Offline steps complete only on a confirmed BGFX scene submission.
    if (!exporting::isOfflineRenderActivityActive()) game::native::sceneComplete(c, true);
}

namespace detail {

bool hookClientView(bool enable) {
    static ClientViewHookState state;

    auto installAll = [] {
        if (!state.moveIsolation) state.moveIsolation = game::compat::hookClientMoveIsolation(true);
        return state.moveIsolation && installHookFlag<WindowsPlaybackRenderedFovHook>(state.renderedFov)
            && installHookFlag<WindowsPlaybackLocalViewFrameHook>(state.localViewFrame)
            && installHookFlag<WindowsPlaybackInventorySlotHook>(state.inventorySlot)
            && installHookFlag<WindowsPlaybackInventoryContentHook>(state.inventoryContent)
            && installHookFlag<WindowsPlaybackPlayerHotbarHook>(state.playerHotbar)
            && installHookFlag<WindowsPlaybackMobEquipmentHook>(state.mobEquipment);
    };
    auto removeAll = [] {
        removeHookFlag<WindowsPlaybackMobEquipmentHook>(state.mobEquipment);
        removeHookFlag<WindowsPlaybackPlayerHotbarHook>(state.playerHotbar);
        removeHookFlag<WindowsPlaybackInventoryContentHook>(state.inventoryContent);
        removeHookFlag<WindowsPlaybackInventorySlotHook>(state.inventorySlot);
        removeHookFlag<WindowsPlaybackLocalViewFrameHook>(state.localViewFrame);
        removeHookFlag<WindowsPlaybackRenderedFovHook>(state.renderedFov);
        if (state.moveIsolation && game::compat::hookClientMoveIsolation(false)) state.moveIsolation = false;
        return !state.moveIsolation && !state.renderedFov && !state.localViewFrame && state.hudHandlersRemoved();
    };

    if (enable) {
        if (installAll()) return true;
        bool const removed = removeAll();
        log::error(game::activeContext(),
            "Unable to install client view hooks (renderedFov={}, localViewFrame={}, hudHandlers={}, rollback={})",
            state.renderedFov,
            state.localViewFrame,
            state.hudHandlersInstalled(),
            removed
        );
        return false;
    }

    if (removeAll()) return true;
    bool const restored = installAll();
    log::error(game::activeContext(),
        "Unable to remove all client view hooks; runtime restoration={} (renderedFov={}, "
        "localViewFrame={}, hudHandlers={})",
        restored,
        state.renderedFov,
        state.localViewFrame,
        state.hudHandlersInstalled()
    );
    return false;
}

} // namespace detail
} // namespace playback::platform::windows::recording
