#pragma once

#include "playback/ports/PlatformHost.h"

#include <memory>

namespace playback {
class Playback;
} // namespace playback

namespace playback::platform {

struct PlatformBundle {
    std::unique_ptr<ports::IPlatformHost> host;
};

[[nodiscard]] PlatformBundle createPlatformBundle(Playback& owner);

} // namespace playback::platform
