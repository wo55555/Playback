#pragma once

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/utils/container/LinkedHashMap.h"

#include <string>
#include <string_view>

namespace playback::core::format {

struct PlaybackChunkMeta {
    int  duration          = 0;
    bool forcePlaySnapshot = false;
};

struct PlaybackMeta {
    static constexpr int SchemaVersion = 1;

    int         schemaVersion{SchemaVersion};
    std::string replayUuid;
    std::string name = "Unnamed";
    std::string worldName;
    int         totalTicks = 0;
    std::string gameVersion;
    int         protocolVersion{0};
    int         storageVersion{0};

    utils::container::LinkedHashMap<std::string, PlaybackChunkMeta> chunks;

    static PlaybackMeta       fromJson(std::string_view json);
    [[nodiscard]] std::string toJson() const;

    [[nodiscard]] static std::string      currentGameVersion();
    [[nodiscard]] static int              currentProtocolVersion();
    [[nodiscard]] ReplayVersionInfo       versionInfo() const;
    [[nodiscard]] ReplayCompatibilityMode compatibilityWithRuntime() const;
    [[nodiscard]] bool                    isCompatibleWithRuntime() const;
};

} // namespace playback::core::format
