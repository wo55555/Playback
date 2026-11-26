#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

namespace playback::core::ui {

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
