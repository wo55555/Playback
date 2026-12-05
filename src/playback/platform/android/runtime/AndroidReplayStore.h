#pragma once

#include "playback/core/replay/PacketReplaySession.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace playback::platform::android {

// Minimal loader for legacy Android replays storing camera tracks in android_track.json.
class AndroidReplayStore {
public:
    [[nodiscard]] static bool loadLegacyReplay(
        std::filesystem::path const&    archivePath,
        core::replay::LegacyReplayData& outData,
        std::string&                    outError,
        std::string_view                runtimeGameVersion     = {},
        int                             runtimeProtocolVersion = 0
    );
};

} // namespace playback::platform::android
