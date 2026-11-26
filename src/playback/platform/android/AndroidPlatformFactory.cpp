#include "playback/platform/PlatformFactory.h"

#if defined(__ANDROID__)

#include "playback/platform/android/AndroidGameChrome.h"
#include "playback/platform/android/AndroidMediaBackend.h"
#include "playback/platform/android/AndroidOverlayBackend.h"
#include "playback/platform/android/AndroidPlatformHost.h"

#include <memory>

namespace playback::platform {

PlatformBundle createPlatformBundle(Playback& owner) {
    PlatformBundle bundle;
    bundle.host    = std::make_unique<android::AndroidPlatformHost>(owner);
    bundle.overlay = std::make_unique<android::AndroidOverlayBackend>();
    bundle.media   = std::make_unique<android::AndroidMediaBackend>();
    bundle.chrome  = std::make_unique<android::AndroidGameChrome>();
    return bundle;
}

} // namespace playback::platform

#endif
