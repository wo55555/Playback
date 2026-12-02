#include "playback/game/variants/hand/HandHooksVariant.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/renderer/BaseActorRenderContext.h"
#include "mc/client/renderer/game/ItemInHandRenderer.h"
#include "mc/deps/core/math/Matrix.h"
#include "mc/world/actor/player/Player.h"

#include <atomic>

namespace playback::game::variants {

namespace {

std::atomic<HandHookCallbacks const*> gCallbacks{nullptr};

LL_TYPE_INSTANCE_HOOK(
    HandRenderFirstPersonHook,
    ll::memory::HookPriority::High,
    ItemInHandRenderer,
    &ItemInHandRenderer::renderFirstPerson,
    void,
    BaseActorRenderContext& context,
    Matrix const&           prevProj,
    ItemContextFlags        itemFlags
) {
    auto const* cb = gCallbacks.load(std::memory_order_acquire);
    if (!cb || !cb->withRenderFirstPerson) {
        origin(context, prevProj, itemFlags);
        return;
    }
    auto callOrigin = [&] { origin(context, prevProj, itemFlags); };
    cb->withRenderFirstPerson(
        *this,
        context,
        true,
        [](void* data) { (*static_cast<decltype(callOrigin)*>(data))(); },
        &callOrigin
    );
}

LL_TYPE_INSTANCE_HOOK(
    HandOffhandItemHook,
    ll::memory::HookPriority::High,
    ItemInHandRenderer,
    &ItemInHandRenderer::renderOffhandItem,
    void,
    BaseActorRenderContext& context,
    Player&                 player,
    ItemContextFlags        itemFlags
) {
    auto const* cb     = gCallbacks.load(std::memory_order_acquire);
    auto&       target = (cb && cb->handPlayer) ? cb->handPlayer(player) : player;
    if (!cb || !cb->withObserverHandRenderer) {
        origin(context, target, itemFlags);
        return;
    }
    auto callOrigin = [&] { origin(context, target, itemFlags); };
    cb->withObserverHandRenderer(
        context,
        target,
        [](void* data) { (*static_cast<decltype(callOrigin)*>(data))(); },
        &callOrigin
    );
}

} // namespace

void setHandHookCallbacks(HandHookCallbacks const* callbacks) noexcept {
    gCallbacks.store(callbacks, std::memory_order_release);
}

void appendHandHookSlots(std::vector<HookSlot>& slots) {
    slots.push_back(makeHookSlot<HandRenderFirstPersonHook>("renderFirstPerson"));
    slots.push_back(makeHookSlot<HandOffhandItemHook>("offhandItem"));
}

} // namespace playback::game::variants
