#include "playback/platform/PlatformFactory.h"

#if defined(__ANDROID__)

#include "playback/platform/android/AndroidPlatformHost.h"
#include "playback/platform/android/AndroidReplaySessionAdapter.h"
#include "playback/platform/common/LibzipArchive.h"

#include <memory>

namespace playback::platform {

PlatformBundle createPlatformBundle(Playback& owner) {
    PlatformBundle bundle;
    bundle.host                = std::make_unique<android::AndroidPlatformHost>(owner);
    bundle.zipArchive          = std::make_unique<common::LibzipArchive>();
    bundle.createReplaySession = []() { return std::make_unique<android::AndroidReplaySessionAdapter>(); };
    return bundle;
}

} // namespace playback::platform

#endif
