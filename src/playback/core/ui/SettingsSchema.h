#pragma once

#include "playback/game/System.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::ui {

[[nodiscard]] inline std::string_view preferenceFileName(game::PreferenceFile file) noexcept {
    switch (file) {
    case game::PreferenceFile::EditorLayout: return "editor-layout.json";
    case game::PreferenceFile::RecordingIndicator: return "recording-indicator.json";
    case game::PreferenceFile::Replay: return "replay.json";
    case game::PreferenceFile::Config: return "config.json";
    }
    return "";
}

[[nodiscard]] constexpr bool usesLegacyModRootFallback(game::PreferenceFile file) noexcept {
    return file == game::PreferenceFile::EditorLayout;
}

[[nodiscard]] inline std::string normalizeLocaleTag(std::string_view raw) {
    if (raw.empty()) return "en_US";
    std::string tag(raw);
    std::ranges::replace(tag, '-', '_');
    return tag;
}

enum class SettingGroup : uint8_t { Interface, Recording, Replay, Audio, Viewport };

enum class SettingControlKind : uint8_t { Toggle, IntSlider, FloatSlider, Choice };

struct SettingChoice {
    std::string_view value;
    std::string_view labelKey;
};

struct SettingDescriptor {
    std::string_view           id;
    SettingGroup               group;
    SettingControlKind         kind;
    std::string_view           labelKey;
    std::string_view           descriptionKey;
    float                      minValue{0.0f};
    float                      maxValue{1.0f};
    float                      step{0.0f};
    std::vector<SettingChoice> choices;
};

[[nodiscard]] std::vector<SettingDescriptor> const& playbackSettingsSchema();

} // namespace playback::core::ui
