#include "playback/game/variants/bgfx/BgfxLifecycleVariant.h"

namespace playback::game::variants {

void setBgfxLifecycleCallbacks(BgfxLifecycleCallbacks const*) noexcept {}

bool installBgfxLifecycleInitHook() { return true; }

bool uninstallBgfxLifecycleInitHook() { return true; }

bool installBgfxLifecycleShutdownHook() { return true; }

bool uninstallBgfxLifecycleShutdownHook() { return true; }

} // namespace playback::game::variants
