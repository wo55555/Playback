#include "playback/platform/PlatformFactory.h"

#if defined(__ANDROID__)

#include "playback/platform/android/AndroidPlatformHost.h"

#include <memory>

namespace playback::platform {

PlatformBundle createPlatformBundle(Playback& owner) {
    PlatformBundle bundle;
    bundle.host = std::make_unique<android::AndroidPlatformHost>(owner);
    return bundle;
}

} // namespace playback::platform

#endif
