#pragma once

#include "playback/core/format/ReplayCompatibility.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::io {

enum class ReplaySort {
    LastModified,
    ReplayName,
    WorldName,
    Duration,
    FileSize,
};

struct ReplaySummary {
    std::filesystem::path                 path;
    std::string                           replayId;
    std::string                           replayName;
    std::string                           worldName;
    std::string                           gameVersion;
    int                                   protocolVersion   = 0;
    core::format::ReplayCompatibilityMode compatibilityMode = core::format::ReplayCompatibilityMode::Incompatible;
    int                                   durationTicks     = 0;
    int                                   totalTicks        = 0;
    std::uintmax_t                        fileSize          = 0;
    std::filesystem::file_time_type       lastModified{};
    bool                                  canOpen = false;
    std::string                           problem;

    [[nodiscard]] std::string displayName() const;
    [[nodiscard]] bool        matches(std::string_view filter) const;
};

class ReplayLibrary {
public:
    [[nodiscard]] static std::vector<ReplaySummary> loadReplays();
    [[nodiscard]] static std::vector<ReplaySummary> loadReplays(std::filesystem::path const& replayDir);
    [[nodiscard]] static std::string                readThumbnailPng(std::filesystem::path const& path);

    static void sortReplays(
        std::vector<ReplaySummary>& replays,
        ReplaySort                  sort       = ReplaySort::LastModified,
        bool                        descending = true
    );

    [[nodiscard]] static std::vector<ReplaySummary>
    filterReplays(std::vector<ReplaySummary> const& replays, std::string_view filter);

    // Paths and archive filenames are exact. Only a bare stem may match either archive extension.
    [[nodiscard]] static std::optional<ReplaySummary> findReplay(std::string_view replayIdOrPath);

    [[nodiscard]] static bool importReplay(std::filesystem::path const& source, std::string& error);
    // Non-default fileSize and lastModified values are checked against the archive before deletion.
    [[nodiscard]] static bool deleteReplay(ReplaySummary const& replay, std::string& error);
    [[nodiscard]] static bool showInFolder(ReplaySummary const& replay);

    [[nodiscard]] static bool renameReplay(ReplaySummary const& replay, std::string_view newName, std::string& error);
};

} // namespace playback::io
