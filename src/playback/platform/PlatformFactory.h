#pragma once

#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"

#include <memory>

namespace playback {
class Playback;
} // namespace playback

namespace playback::platform {

struct PlatformBundle {
    std::unique_ptr<ports::IPlatformHost> host;
    std::unique_ptr<ports::IZipArchive>   zipArchive;
};

[[nodiscard]] PlatformBundle createPlatformBundle(Playback& owner);

} // namespace playback::platform
