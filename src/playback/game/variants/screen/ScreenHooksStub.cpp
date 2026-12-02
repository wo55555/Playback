#include "playback/game/variants/screen/ScreenHooksVariant.h"

namespace playback::game::variants {

void setStartMenuEventsCallback(StartMenuEventsCallback) noexcept {}

bool installStartMenuEventsHook() { return true; }

bool uninstallStartMenuEventsHook() { return true; }

void setPauseRegisterEventsCallback(PauseRegisterEventsCallback) noexcept {}

bool installPauseRegisterEventsHook() { return true; }

bool uninstallPauseRegisterEventsHook() { return true; }

void setHudRegisterEventsCallback(HudRegisterEventsCallback) noexcept {}

bool installHudRegisterEventsHook() { return true; }

bool uninstallHudRegisterEventsHook() { return true; }

void setShouldSuppressPauseMenuCallback(ShouldSuppressPauseMenuCallback) noexcept {}

bool installOpenPauseMenuHook() { return true; }

bool uninstallOpenPauseMenuHook() { return true; }

void setConsumeForcedGuiScaleCallback(ConsumeForcedGuiScaleCallback) noexcept {}

bool supportsGuiScaleHook() noexcept { return false; }

bool installGuiScaleHook() { return true; }

bool uninstallGuiScaleHook() { return true; }

void setShouldKeepContainerOpenCallback(ShouldKeepContainerOpenCallback) noexcept {}

int installContainerStillValidHook(uintptr_t* outTargetAddress) {
    if (outTargetAddress) *outTargetAddress = 0;
    return 0;
}

bool uninstallContainerStillValidHook() { return true; }

} // namespace playback::game::variants
