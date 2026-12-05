#pragma once

#include "playback/state/ReplayBrowserState.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace playback::platform::android {

struct AndroidRecordedSample {
    int      tick{};
    float    x{};
    float    y{};
    float    z{};
    float    yaw{};
    float    pitch{};
    float    fov{70.0f};
    int      timeOfDay{6000};
    uint32_t packetCount{};
};

struct AndroidRecordedEntity {
    std::string id;
    std::string name;
    float       x{};
    float       y{};
    float       z{};
    bool        isPlayer{};
    bool        isRecorder{};
};

struct AndroidReplayData {
    state::ReplayBrowserEntry          entry;
    std::vector<AndroidRecordedSample> samples;
    std::vector<AndroidRecordedEntity> entities;
    std::vector<uint8_t>               rawPacketBlob;
};

class AndroidReplayStore {
public:
    [[nodiscard]] static state::ReplayBrowserSnapshot scanReplays(
        std::filesystem::path const& replaysDir,
        std::string_view             runtimeGameVersion     = {},
        int                          runtimeProtocolVersion = 0,
        std::uint64_t                revision               = 1
    );

    [[nodiscard]] static bool loadReplay(
        std::filesystem::path const& archivePath,
        AndroidReplayData&           outData,
        std::string&                 outError,
        std::string_view             runtimeGameVersion     = {},
        int                          runtimeProtocolVersion = 0
    );

    [[nodiscard]] static bool saveRecordedReplay(
        std::filesystem::path const& replaysDir,
        AndroidReplayData const&     data,
        std::vector<uint8_t> const&  thumbnailPngBytes,
        std::filesystem::path&       outArchivePath,
        std::string&                 outError
    );

    [[nodiscard]] static bool renameReplay(
        std::filesystem::path const& archivePath,
        std::string const&           newName,
        std::string&                 outError
    );

    [[nodiscard]] static bool deleteReplays(
        std::vector<std::filesystem::path> const& paths,
        std::string&                              outError
    );

    [[nodiscard]] static std::string readThumbnailPng(std::filesystem::path const& archivePath);
};

[[nodiscard]] inline state::ReplayBrowserSnapshot scanReplays(std::filesystem::path const& replaysDir) {
    return AndroidReplayStore::scanReplays(replaysDir);
}

[[nodiscard]] inline bool loadReplay(
    std::filesystem::path const& archivePath,
    AndroidReplayData&           outData,
    std::string&                 outError
) {
    return AndroidReplayStore::loadReplay(archivePath, outData, outError);
}

[[nodiscard]] inline bool saveRecordedReplay(
    std::filesystem::path const& replaysDir,
    AndroidReplayData const&     data,
    std::vector<uint8_t> const&  thumbnailPngBytes,
    std::filesystem::path&       outArchivePath,
    std::string&                 outError
) {
    return AndroidReplayStore::saveRecordedReplay(replaysDir, data, thumbnailPngBytes, outArchivePath, outError);
}

[[nodiscard]] inline bool renameReplay(
    std::filesystem::path const& archivePath,
    std::string const&           newName,
    std::string&                 outError
) {
    return AndroidReplayStore::renameReplay(archivePath, newName, outError);
}

[[nodiscard]] inline bool deleteReplays(
    std::vector<std::filesystem::path> const& paths,
    std::string&                              outError
) {
    return AndroidReplayStore::deleteReplays(paths, outError);
}

} // namespace playback::platform::android
