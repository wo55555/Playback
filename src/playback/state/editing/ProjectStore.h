#pragma once

#include "playback/state/editing/models/EditorStateExt.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::state::editing {

class ProjectStore {
public:
    // Lowercase .playback keeps its flat key. Other archives retain the exact filename in a separate namespace.
    [[nodiscard]] static std::filesystem::path defaultProjectPath(std::string_view replayPath);

    // Includes backup-only projects. Empty means no unambiguous source for loading or migration.
    [[nodiscard]] static std::filesystem::path projectPathForLoad(std::string_view replayPath);

    [[nodiscard]] static std::filesystem::path backupPathFor(std::filesystem::path const& path);

    // Pass each pair to the optional-source rename planner, including destination-only conflicts.
    [[nodiscard]] static std::vector<std::pair<std::filesystem::path, std::filesystem::path>>
    plannedRenameProjectMoves(std::filesystem::path const& oldReplayPath, std::filesystem::path const& newReplayPath);

    [[nodiscard]] static bool
    save(model::EditorStateExt const& project, std::filesystem::path const& path, std::string& error);

    [[nodiscard]] static std::filesystem::path saveRecovery(model::EditorStateExt const& project, std::string& error);

    [[nodiscard]] static bool
    load(std::filesystem::path const& path, model::EditorStateExt& project, std::string& error);

    [[nodiscard]] static bool exists(std::filesystem::path const& path);
};

} // namespace playback::state::editing
