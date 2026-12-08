#pragma once

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/ports/IReplaySession.h"

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::replay {

struct LegacyReplaySample {
    float tick{0.0f};
    float x{0.0f};
    float y{70.0f};
    float z{0.0f};
    float yaw{0.0f};
    float pitch{0.0f};
    float fov{70.0f};
};

struct LegacyReplayData {
    std::string                          displayName;
    std::string                          gameVersion;
    int                                  protocolVersion{0};
    int                                  totalTicks{0};
    std::vector<LegacyReplaySample>      samples;
    std::vector<ports::ReplayPlayerInfo> players;
    std::vector<ports::ReplayEntityInfo> entities;
    format::ReplayCompatibilityReport    compatibility;
};

using LegacyReplayLoaderFn = std::function<bool(
    std::filesystem::path const& path,
    LegacyReplayData&            outData,
    std::string&                 outError,
    std::string_view             runtimeGameVersion,
    int                          runtimeProtocolVersion
)>;

using SaveLayoutPreferencesFn = std::function<void()>;

} // namespace playback::core::replay
