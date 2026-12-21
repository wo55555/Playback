#pragma once

#include "playback/platform/android/runtime/AndroidActivityLifecycleHook.h"

#include <functional>

namespace playback::platform::android {

class AndroidRuntimeBootstrap final {
public:
    void configure(void* vm);
    bool installSurface(std::function<void(int, int, float)> frame);
    bool installRuntime(std::function<void()> update);
    bool shutdown();

private:
    AndroidActivityLifecycleHook mActivity;
    bool mCache{}, mPreview{}, mRuntime{}, mAudio{}, mCapture{};
    bool mEnvironment{}, mVisibility{}, mRenderChunk{}, mFmodNrt{}, mFreeze{}, mBound{}, mDrained{};
};

} // namespace playback::platform::android
