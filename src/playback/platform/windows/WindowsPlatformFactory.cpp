#include "playback/platform/PlatformFactory.h"

#if defined(_WIN32)

#include "playback/platform/windows/WindowsPlatformHost.h"

#include <memory>

namespace playback::platform {

PlatformBundle createPlatformBundle(Playback& owner) {
    PlatformBundle bundle;
    bundle.host = std::make_unique<windows::WindowsPlatformHost>(owner);
    return bundle;
}

} // namespace playback::platform

#endif
