#pragma once

// Internal implementation header — include only from 26.10..26.50 ScreenHooks*.cpp variant TUs.

#include "playback/game/variants/screen/ScreenHooksCommon.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/gui/screens/controllers/ContainerScreenController.h"

#include <cstdint>

namespace playback::game::variants {

namespace {

LL_TYPE_INSTANCE_HOOK(
    ContainerStillValidHook,
    ll::memory::HookPriority::High,
    ContainerScreenController,
    &ContainerScreenController::$_isStillValid,
    bool
) {
    bool const valid = origin();
    if (!valid && detail::shouldKeepContainerOpen()) {
        return true;
    }
    return valid;
}

} // namespace

int installContainerStillValidHook(uintptr_t* outTargetAddress) {
    int const result = ContainerStillValidHook::hook();
    if (result == 0 && outTargetAddress) {
        *outTargetAddress =
            reinterpret_cast<uintptr_t>(ll::memory::toFuncPtr(&ContainerScreenController::$_isStillValid));
    }
    return result;
}

bool uninstallContainerStillValidHook() { return ContainerStillValidHook::unhook(); }

} // namespace playback::game::variants
