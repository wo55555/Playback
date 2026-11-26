#pragma once

#include "playback/ports/GameChrome.h"
#include "playback/ports/MediaBackend.h"
#include "playback/ports/OverlayBackend.h"
#include "playback/ports/PlatformHost.h"

#include <memory>

namespace playback {
class Playback;
} // namespace playback

namespace playback::platform {

struct PlatformBundle {
    std::unique_ptr<ports::IPlatformHost>   host;
    std::unique_ptr<ports::IOverlayBackend> overlay;
    std::unique_ptr<ports::IMediaBackend>   media;
    std::unique_ptr<ports::IGameChrome>     chrome;
};

[[nodiscard]] PlatformBundle createPlatformBundle(Playback& owner);

} // namespace playback::platform
