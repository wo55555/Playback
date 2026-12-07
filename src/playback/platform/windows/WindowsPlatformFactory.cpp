#include "playback/platform/PlatformFactory.h"

#if defined(_WIN32)

#include "playback/platform/common/LibzipArchive.h"
#include "playback/platform/windows/WindowsPlatformHost.h"
#include "playback/platform/windows/WindowsReplaySessionAdapter.h"

#include <memory>

namespace playback::platform {

PlatformBundle createPlatformBundle(Playback& owner) {
    PlatformBundle bundle;
    bundle.host                = std::make_unique<windows::WindowsPlatformHost>(owner);
    bundle.zipArchive          = std::make_unique<common::LibzipArchive>();
    bundle.createReplaySession = []() -> std::unique_ptr<ports::IReplaySession> {
        return std::make_unique<windows::WindowsReplaySessionAdapter>();
    };
    return bundle;
}

} // namespace playback::platform

#endif
