#include "playback/game/variants/screen/ScreenHooksCommon.h"
#include "playback/game/variants/screen/ScreenHooksContainerDirect.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/game/MinecraftGame.h"
#include "mc/client/gui/screens/controllers/HudScreenController.h"
#include "mc/client/gui/screens/controllers/PauseScreenController.h"
#include "mc/client/gui/screens/controllers/StartMenuScreenController.h"

namespace playback::game::variants {

namespace {

LL_TYPE_INSTANCE_HOOK(
    StartMenuEventsHook,
    ll::memory::HookPriority::Normal,
    StartMenuScreenController,
    &StartMenuScreenController::_registerEventHandlers,
    void
) {
    origin();
    detail::dispatchStartMenuEvents(*this);
}

LL_TYPE_INSTANCE_HOOK(
    PauseRecordControlsHook,
    ll::memory::HookPriority::Normal,
    PauseScreenController,
    &PauseScreenController::_registerEventHandlers,
    void
) {
    origin();
    detail::dispatchPauseRegisterEvents(*this);
}

LL_TYPE_INSTANCE_HOOK(
    HudRecordIndicatorBindHook,
    ll::memory::HookPriority::Normal,
    HudScreenController,
    &HudScreenController::_registerEventHandlers,
    void
) {
    origin();
    detail::dispatchHudRegisterEvents(*this);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackPauseHook,
    ll::memory::HookPriority::Highest,
    MinecraftGame,
    &MinecraftGame::$openPauseMenu,
    void
) {
    if (detail::shouldSuppressPauseMenu()) return;
    origin();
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

bool supportsGuiScaleHook() noexcept { return false; }

bool installGuiScaleHook() { return true; }

bool uninstallGuiScaleHook() { return true; }

} // namespace playback::game::variants
