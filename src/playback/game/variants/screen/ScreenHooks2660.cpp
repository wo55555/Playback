#include "playback/game/variants/screen/ScreenHooksCommon.h"
#include "playback/game/variants/screen/ScreenHooksGuiScale.h"
#include "playback/game/variants/screen/ScreenHooksModernUi.h"

#include "playback/game/sym/GameSymbols.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/gui/screens/controllers/ContainerScreenController.h"

#include <cstdint>

namespace playback::game::variants {

namespace {

LL_TYPE_INSTANCE_HOOK(
    ContainerStillValidHook,
    ll::memory::HookPriority::High,
    ContainerScreenController,
    playback::game::sym::resolveAddress(playback::game::sym::keys::ContainerScreenIsStillValid),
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
            playback::game::sym::resolveAddress(playback::game::sym::keys::ContainerScreenIsStillValid);
    }
    return result;
}

bool uninstallContainerStillValidHook() { return ContainerStillValidHook::unhook(); }

} // namespace playback::game::variants
