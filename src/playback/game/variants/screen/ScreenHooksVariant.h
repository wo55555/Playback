#pragma once

#include <cstdint>

class HudScreenController;
class PauseScreenController;
class StartMenuScreenController;

namespace playback::game::variants {

using StartMenuEventsCallback         = void (*)(StartMenuScreenController& controller);
using PauseRegisterEventsCallback     = void (*)(PauseScreenController& controller);
using HudRegisterEventsCallback       = void (*)(HudScreenController& controller);
using ShouldSuppressPauseMenuCallback = bool (*)();
using ConsumeForcedGuiScaleCallback   = float (*)();
using ShouldKeepContainerOpenCallback = bool (*)();

void               setStartMenuEventsCallback(StartMenuEventsCallback callback) noexcept;
[[nodiscard]] bool installStartMenuEventsHook();
[[nodiscard]] bool uninstallStartMenuEventsHook();

void               setPauseRegisterEventsCallback(PauseRegisterEventsCallback callback) noexcept;
[[nodiscard]] bool installPauseRegisterEventsHook();
[[nodiscard]] bool uninstallPauseRegisterEventsHook();

void               setHudRegisterEventsCallback(HudRegisterEventsCallback callback) noexcept;
[[nodiscard]] bool installHudRegisterEventsHook();
[[nodiscard]] bool uninstallHudRegisterEventsHook();

void               setShouldSuppressPauseMenuCallback(ShouldSuppressPauseMenuCallback callback) noexcept;
[[nodiscard]] bool installOpenPauseMenuHook();
[[nodiscard]] bool uninstallOpenPauseMenuHook();

void               setConsumeForcedGuiScaleCallback(ConsumeForcedGuiScaleCallback callback) noexcept;
[[nodiscard]] bool supportsGuiScaleHook() noexcept;
[[nodiscard]] bool installGuiScaleHook();
[[nodiscard]] bool uninstallGuiScaleHook();

void               setShouldKeepContainerOpenCallback(ShouldKeepContainerOpenCallback callback) noexcept;
[[nodiscard]] int  installContainerStillValidHook(uintptr_t* outTargetAddress = nullptr);
[[nodiscard]] bool uninstallContainerStillValidHook();

} // namespace playback::game::variants
