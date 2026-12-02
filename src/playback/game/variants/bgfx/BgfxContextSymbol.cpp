#include "playback/game/variants/bgfx/BgfxLifecycleVariant.h"

#include "playback/game/sym/GameSymbols.h"
#include "playback/ports/PlatformHost.h"

#include "ll/api/memory/Hook.h"
#include "mc/external/bgfx/Context.h"

#include <atomic>

namespace playback::game::variants {

namespace {

std::atomic<BgfxLifecycleCallbacks const*> gCallbacks{nullptr};

class ScopedLifecycleDetour {
public:
    explicit ScopedLifecycleDetour(BgfxLifecycleCallbacks const* callbacks) noexcept : mCallbacks(callbacks) {
        if (mCallbacks && mCallbacks->enterDetour) mCallbacks->enterDetour();
    }
    ~ScopedLifecycleDetour() {
        if (mCallbacks && mCallbacks->leaveDetour) mCallbacks->leaveDetour();
    }
    ScopedLifecycleDetour(ScopedLifecycleDetour const&)            = delete;
    ScopedLifecycleDetour& operator=(ScopedLifecycleDetour const&) = delete;

private:
    BgfxLifecycleCallbacks const* mCallbacks;
};

LL_TYPE_INSTANCE_HOOK(
    BgfxShutdownBeginHook,
    ll::memory::HookPriority::Highest,
    bgfx::Context,
    playback::game::sym::resolveAddress(playback::game::sym::keys::BgfxContextShutdownBegin),
    void
) {
    auto const* const     cb = gCallbacks.load(std::memory_order_acquire);
    ScopedLifecycleDetour activeDetour(cb);
    if (cb && cb->isStopping && !cb->isStopping() && cb->onBeforeShutdown && !cb->onBeforeShutdown()) {
        ports::logError("BGFX shutdown: overlay GPU work did not drain");
    }
    origin();
}

LL_TYPE_INSTANCE_HOOK(
    BgfxInitFinalizeHook,
    ll::memory::HookPriority::Highest,
    bgfx::Context,
    &bgfx::Context::_initFinalize,
    bool
) {
    auto const* const     cb = gCallbacks.load(std::memory_order_acquire);
    ScopedLifecycleDetour activeDetour(cb);
    if (cb && cb->isStopping && !cb->isStopping() && cb->onBeforeInit && !cb->onBeforeInit()) {
        ports::logError("Unable to install replay ImGui timeline hooks before BGFX renderer initialization");
    }
    bool const initialized = origin();
    if (initialized && cb && cb->onAfterInit) {
        cb->onAfterInit(false);
    }
    return initialized;
}

} // namespace

void setBgfxLifecycleCallbacks(BgfxLifecycleCallbacks const* callbacks) noexcept {
    gCallbacks.store(callbacks, std::memory_order_release);
}

bool installBgfxLifecycleInitHook() { return BgfxInitFinalizeHook::hook() == 0; }

bool uninstallBgfxLifecycleInitHook() { return BgfxInitFinalizeHook::unhook(); }

bool installBgfxLifecycleShutdownHook() { return BgfxShutdownBeginHook::hook() == 0; }

bool uninstallBgfxLifecycleShutdownHook() { return BgfxShutdownBeginHook::unhook(); }

} // namespace playback::game::variants
