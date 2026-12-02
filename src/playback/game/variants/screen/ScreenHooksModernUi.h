#pragma once

// Internal implementation header — include only from 26.40+ ScreenHooks*.cpp variant TUs.

#include "playback/game/variants/screen/ScreenHooksCommon.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/gui/SceneStackNavigation.h"
#include "mc/client/gui/screens/controllers/HudScreenController.h"
#include "mc/client/gui/screens/controllers/PauseScreenController.h"
#include "mc/client/gui/screens/controllers/StartMenuScreenController.h"

#include <memory>
#include <utility>

namespace playback::game::variants {

namespace {

// 26.40+ inlined _registerEventHandlers into StartMenuScreenController's constructor; hook $onCreation instead.
LL_TYPE_INSTANCE_HOOK(
    StartMenuEventsHook,
    ll::memory::HookPriority::Normal,
    StartMenuScreenController,
    &StartMenuScreenController::$onCreation,
    void
) {
    origin();
    detail::dispatchStartMenuEvents(*this);
}

LL_TYPE_INSTANCE_HOOK(
    PauseRecordControlsHook,
    ll::memory::HookPriority::Normal,
    PauseScreenController,
    &PauseScreenController::$ctor,
    void*,
    std::shared_ptr<PauseScreenModel> model,
    bool                              overlaySocialDrawerOnce
) {
    auto* result = origin(std::move(model), overlaySocialDrawerOnce);
    detail::dispatchPauseRegisterEvents(*this);
    return result;
}

LL_TYPE_INSTANCE_HOOK(
    HudRecordIndicatorBindHook,
    ll::memory::HookPriority::Normal,
    HudScreenController,
    &HudScreenController::$ctor,
    void*,
    std::shared_ptr<ClientInstanceScreenModel> model
) {
    auto* result = origin(std::move(model));
    detail::dispatchHudRegisterEvents(*this);
    return result;
}

LL_STATIC_HOOK(
    PlaybackPauseHook,
    ll::memory::HookPriority::Highest,
    &SceneStackNavigation::openPauseMenu,
    void,
    ::IMinecraftGame& minecraftGame
) {
    if (detail::shouldSuppressPauseMenu()) return;
    origin(minecraftGame);
}

} // namespace

bool installStartMenuEventsHook() { return StartMenuEventsHook::hook() == 0; }

bool uninstallStartMenuEventsHook() { return StartMenuEventsHook::unhook(); }

bool installPauseRegisterEventsHook() { return PauseRecordControlsHook::hook() == 0; }

bool uninstallPauseRegisterEventsHook() { return PauseRecordControlsHook::unhook(); }

bool installHudRegisterEventsHook() { return HudRecordIndicatorBindHook::hook() == 0; }

bool uninstallHudRegisterEventsHook() { return HudRecordIndicatorBindHook::unhook(); }

bool installOpenPauseMenuHook() { return PlaybackPauseHook::hook() == 0; }

bool uninstallOpenPauseMenuHook() { return PlaybackPauseHook::unhook(); }

} // namespace playback::game::variants
