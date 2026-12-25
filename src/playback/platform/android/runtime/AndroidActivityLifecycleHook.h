#pragma once

#include <functional>
#include <memory>

namespace playback::platform::android {

class AndroidActivityLifecycleHook {
public:
    AndroidActivityLifecycleHook() = default;
    ~AndroidActivityLifecycleHook();

    AndroidActivityLifecycleHook(AndroidActivityLifecycleHook const&)            = delete;
    AndroidActivityLifecycleHook& operator=(AndroidActivityLifecycleHook const&) = delete;

    bool               install(std::function<void()> onPause, std::function<void()> onResume);
    [[nodiscard]] bool uninstall();
    [[nodiscard]] bool isInstalled() const noexcept;
    [[nodiscard]] bool hasRetainedState() const noexcept;

private:
    struct State;
    std::shared_ptr<State> mState;
};

} // namespace playback::platform::android
