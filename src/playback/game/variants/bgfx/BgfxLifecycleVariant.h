#pragma once

namespace playback::game::variants {

struct BgfxLifecycleCallbacks {
    void (*enterDetour)(){};
    void (*leaveDetour)(){};
    bool (*isStopping)(){};
    bool (*onBeforeInit)(){};
    void (*onAfterInit)(bool clearD3D12Active){};
    bool (*onBeforeShutdown)(){};
};

void setBgfxLifecycleCallbacks(BgfxLifecycleCallbacks const* callbacks) noexcept;

[[nodiscard]] bool installBgfxLifecycleInitHook();
[[nodiscard]] bool uninstallBgfxLifecycleInitHook();

[[nodiscard]] bool installBgfxLifecycleShutdownHook();
[[nodiscard]] bool uninstallBgfxLifecycleShutdownHook();

} // namespace playback::game::variants
