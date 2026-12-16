#pragma once

#include "playback/core/replay/LegacyReplayTypes.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace playback::core::replay {

// Automatic fallback requires a legacy marker and no evidence of packet chunks.
[[nodiscard]] bool isLegacyReplayArchive(std::filesystem::path const& archivePath);

// Minimal loader for legacy replays storing camera tracks in android_track.json.
[[nodiscard]] bool loadLegacyReplay(
    std::filesystem::path const& archivePath,
    LegacyReplayData&            outData,
    std::string&                 outError,
    std::string_view             runtimeGameVersion     = {},
    int                          runtimeProtocolVersion = 0
);

} // namespace playback::core::replay
