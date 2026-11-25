#pragma once

#include "playback/core/i18n/I18n.h"

#include <string>
#include <string_view>

namespace playback::editor::ui {

// Resolves a history label key through Playback's active locale, returning the key as-is if missing.
[[nodiscard]] inline std::string translateHistoryLabel(std::string_view key) {
    if (key.empty()) return {};
    return playback::i18n::lookup(key);
}

} // namespace playback::editor::ui
