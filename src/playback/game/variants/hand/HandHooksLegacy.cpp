#include "playback/game/variants/hand/HandHooksVariant.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/gui/screens/InGamePlayScreen.h"
#include "mc/client/renderer/BaseActorRenderContext.h"
#include "mc/client/renderer/game/ItemInHandRenderer.h"
#include "mc/world/actor/player/Player.h"

#include <atomic>

namespace playback::game::variants {

namespace {

std::atomic<HandHookCallbacks const*> gCallbacks{nullptr};

Player& resolveHandPlayer(Player& player) {
    auto const* cb = gCallbacks.load(std::memory_order_acquire);
    return (cb && cb->handPlayer) ? cb->handPlayer(player) : player;
}

LL_TYPE_INSTANCE_HOOK(
    HandShowHook,
    ll::memory::HookPriority::High,
    InGamePlayScreen,
    &InGamePlayScreen::_showHand,
    bool
) {
    auto const  shown = origin();
    auto const* cb    = gCallbacks.load(std::memory_order_acquire);
    return shown || (cb && cb->hasSubjectPlayer && cb->hasSubjectPlayer());
}

LL_TYPE_INSTANCE_HOOK(
    HandRenderFirstPersonHook,
    ll::memory::HookPriority::High,
    ItemInHandRenderer,
    &ItemInHandRenderer::renderFirstPerson,
    void,
    BaseActorRenderContext& context,
    ItemContextFlags        itemFlags
) {
    auto const* cb = gCallbacks.load(std::memory_order_acquire);
    if (!cb || !cb->withRenderFirstPerson) {
        origin(context, itemFlags);
        return;
    }
    auto callOrigin = [&] { origin(context, itemFlags); };
    cb->withRenderFirstPerson(
        *this,
        context,
        false,
        [](void* data) { (*static_cast<decltype(callOrigin)*>(data))(); },
        &callOrigin
    );
}

LL_TYPE_INSTANCE_HOOK(
    HandHandsHook,
    ll::memory::HookPriority::High,
    ItemInHandRenderer,
    &ItemInHandRenderer::_renderFirstPersonHandsAndAttachables,
    void,
    BaseActorRenderContext& context,
    Player&                 player
) {
    auto const* cb     = gCallbacks.load(std::memory_order_acquire);
    auto&       target = resolveHandPlayer(player);
    if (!cb || !cb->withObserverHandRenderer) {
        origin(context, target);
        return;
    }
    auto callOrigin = [&] { origin(context, target); };
    cb->withObserverHandRenderer(
        context,
        target,
        [](void* data) { (*static_cast<decltype(callOrigin)*>(data))(); },
        &callOrigin
    );
}

LL_TYPE_INSTANCE_HOOK(
    HandMainHandHook,
    ll::memory::HookPriority::High,
    ItemInHandRenderer,
    &ItemInHandRenderer::_renderItemInMainHand,
    void,
    BaseActorRenderContext& context,
    Player&                 player,
    float                   inverseArmHeight,
    float                   attackValue,
    float                   unknown
) {
    origin(context, resolveHandPlayer(player), inverseArmHeight, attackValue, unknown);
}

LL_TYPE_INSTANCE_HOOK(
    HandOffhandHook,
    ll::memory::HookPriority::High,
    ItemInHandRenderer,
    &ItemInHandRenderer::_renderItemInOffhand,
    void,
    BaseActorRenderContext& context,
    Player&                 player,
    float                   a,
    float                   b,
    float                   c
) {
    origin(context, resolveHandPlayer(player), a, b, c);
}

LL_TYPE_INSTANCE_HOOK(
    HandShouldRenderOffhandHook,
    ll::memory::HookPriority::High,
    ItemInHandRenderer,
    &ItemInHandRenderer::_shouldRenderOffhandItem,
    bool,
    Player& player
) {
    return origin(resolveHandPlayer(player));
}

LL_TYPE_INSTANCE_HOOK(
    HandMainhandItemHook,
    ll::memory::HookPriority::High,
    ItemInHandRenderer,
    &ItemInHandRenderer::renderMainhandItem,
    void,
    BaseActorRenderContext& context,
    Player&                 player,
    ItemContextFlags        itemFlags
) {
    origin(context, resolveHandPlayer(player), itemFlags);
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
    origin(context, resolveHandPlayer(player), itemFlags);
}

} // namespace

void setHandHookCallbacks(HandHookCallbacks const* callbacks) noexcept {
    gCallbacks.store(callbacks, std::memory_order_release);
}

void appendHandHookSlots(std::vector<HookSlot>& slots) {
    slots.push_back(makeHookSlot<HandShowHook>("showHand"));
    slots.push_back(makeHookSlot<HandRenderFirstPersonHook>("renderFirstPerson"));
    slots.push_back(makeHookSlot<HandHandsHook>("hands"));
    slots.push_back(makeHookSlot<HandMainHandHook>("mainHand"));
    slots.push_back(makeHookSlot<HandOffhandHook>("offhand"));
    slots.push_back(makeHookSlot<HandShouldRenderOffhandHook>("shouldRenderOffhand"));
    slots.push_back(makeHookSlot<HandMainhandItemHook>("mainhandItem"));
    slots.push_back(makeHookSlot<HandOffhandItemHook>("offhandItem"));
}

} // namespace playback::game::variants
