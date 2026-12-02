#include "playback/game/variants/bgfx/BgfxLifecycleVariant.h"

#include "playback/ports/PlatformHost.h"

#include "ll/api/memory/Hook.h"
#include "mc/external/bgfx/RendererContextD3D11.h"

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
    RendererD3D11ShutdownHook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d11::RendererContextD3D11,
    &bgfx::d3d11::RendererContextD3D11::shutdown,
    void
) {
    auto const* const     cb = gCallbacks.load(std::memory_order_acquire);
    ScopedLifecycleDetour activeDetour(cb);
    if (cb && cb->isStopping && !cb->isStopping() && cb->onBeforeShutdown && !cb->onBeforeShutdown()) {
        ports::logError("D3D11 shutdown: overlay GPU work did not drain");
    }
    origin();
}

LL_TYPE_INSTANCE_HOOK(
    RendererD3D11InitHook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d11::RendererContextD3D11,
    &bgfx::d3d11::RendererContextD3D11::init,
    bool,
    bgfx::Init const& init
) {
    auto const* const     cb = gCallbacks.load(std::memory_order_acquire);
    ScopedLifecycleDetour activeDetour(cb);
    if (cb && cb->isStopping && !cb->isStopping() && cb->onBeforeInit && !cb->onBeforeInit()) {
        ports::logError("Unable to install replay ImGui timeline hooks before D3D11 renderer initialization");
    }
    bool const initialized = origin(init);
    if (initialized && cb && cb->onAfterInit) {
        cb->onAfterInit(true);
    }
    return initialized;
}

} // namespace

void setBgfxLifecycleCallbacks(BgfxLifecycleCallbacks const* callbacks) noexcept {
    gCallbacks.store(callbacks, std::memory_order_release);
}

bool installBgfxLifecycleInitHook() { return RendererD3D11InitHook::hook() == 0; }

bool uninstallBgfxLifecycleInitHook() { return RendererD3D11InitHook::unhook(); }

bool installBgfxLifecycleShutdownHook() { return RendererD3D11ShutdownHook::hook() == 0; }

bool uninstallBgfxLifecycleShutdownHook() { return RendererD3D11ShutdownHook::unhook(); }

} // namespace playback::game::variants
