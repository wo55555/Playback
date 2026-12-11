#pragma once

#include "playback/core/replay/ReplayTypes.h"
#include "playback/state/EditorState.h"

#include <algorithm>
#include <span>
#include <string>
#include <string_view>

namespace playback::editor::ui {

// Display name for a followed subject. `recorderLabel` and `unnamedLabel` are already translated.
// An entity missing from this frame's list keeps `cachedLabel` when one was published; otherwise the choice id.
[[nodiscard]] inline std::string resolveSubjectLabel(
    std::span<state::ReplayPlayerView const> players,
    std::span<state::ReplayEntityView const> entities,
    std::string_view                         uuid,
    std::string_view                         cachedLabel,
    std::string_view                         recorderLabel,
    std::string_view                         unnamedLabel
) {
    if (uuid.empty()) return std::string{recorderLabel};

    auto const rawName = [&](state::ReplayPlayerView const& player) {
        if (player.name.empty() || player.name == player.uuid) return std::string{unnamedLabel};
        return player.name;
    };
    auto const duplicated = [&](std::string const& name) {
        int count = 0;
        for (auto const& player : players) {
            if (rawName(player) == name) ++count;
        }
        return count > 1;
    };

    if (core::replay::parseEntityChoice(uuid)) {
        for (auto const& entity : entities) {
            if (entity.choice == uuid) return entity.label;
        }
        if (!cachedLabel.empty()) return std::string{cachedLabel};
        return std::string{uuid};
    }
    for (auto const& player : players) {
        if (player.uuid != uuid) continue;
        std::string label = rawName(player);
        if (player.name.empty() || player.name == player.uuid || duplicated(label)) {
            label += "  " + std::string(player.uuid.substr(0, std::min<size_t>(8, player.uuid.size())));
        }
        return label;
    }
    return std::string{unnamedLabel} + "  " + std::string(uuid.substr(0, std::min<size_t>(8, uuid.size())));
}

} // namespace playback::editor::ui
