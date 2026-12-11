#include "playback/platform/PlatformFactory.h"

#if defined(_WIN32)

#include "playback/platform/io/LibzipArchive.h"
#include "playback/platform/windows/WindowsPlatformHost.h"
#include "playback/platform/windows/WindowsProcessIdentity.h"
#include "playback/platform/windows/WindowsProcessRunner.h"
#include "playback/platform/windows/WindowsReplaySessionAdapter.h"

#include <memory>

namespace playback::platform {

PlatformBundle createPlatformBundle(Playback& owner) {
    PlatformBundle bundle;
    bundle.host                = std::make_unique<windows::WindowsPlatformHost>(owner);
    bundle.zipArchive          = std::make_unique<io::LibzipArchive>();
    bundle.processRunner       = std::make_unique<windows::WindowsProcessRunner>();
    bundle.processIdentity     = std::make_unique<windows::WindowsProcessIdentity>();
    bundle.createReplaySession = []() -> std::unique_ptr<ports::IReplaySession> {
        return std::make_unique<windows::WindowsReplaySessionAdapter>();
    };
    return bundle;
}

} // namespace playback::platform

#endif
