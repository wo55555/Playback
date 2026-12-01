#pragma once

#include "ExportTypes.h"

#include <cstdint>

namespace playback::exporting {

// Why a transparent background export cannot run right now; None means it can.
enum class TransparentBackgroundBlock : uint8_t {
    None               = 0,
    Renderer           = 1, // Vibrant Visuals or ray tracing replace the vanilla sky.
    SkyInactive        = 2, // Not the Overworld, or the camera is under liquid.
    FormatWithoutAlpha = 3,
};

struct TransparentBackgroundConditions {
    bool vanillaRenderer{true};
    bool skyApplicable{true};
    bool formatSupportsAlpha{true};
};

inline constexpr uint32_t DefaultTransparentKeyColor = 0x00FF00;

[[nodiscard]] constexpr TransparentBackgroundBlock
transparentBackgroundBlock(TransparentBackgroundConditions const& conditions) noexcept {
    if (!conditions.vanillaRenderer) return TransparentBackgroundBlock::Renderer;
    if (!conditions.skyApplicable) return TransparentBackgroundBlock::SkyInactive;
    if (!conditions.formatSupportsAlpha) return TransparentBackgroundBlock::FormatWithoutAlpha;
    return TransparentBackgroundBlock::None;
}

// The world page's colour is kept when its solid sky is already on, so the preview and the key agree.
[[nodiscard]] constexpr uint32_t transparentKeyColor(bool solidSkyEnabled, uint32_t solidSkyColor) noexcept {
    return solidSkyEnabled ? solidSkyColor & 0xFFFFFF : DefaultTransparentKeyColor;
}

[[nodiscard]] char const* transparentBackgroundBlockMessage(TransparentBackgroundBlock block) noexcept;

// Live check against the current renderer and the last rendered view; for the export page and export start.
[[nodiscard]] TransparentBackgroundBlock queryTransparentBackground(ExportSettings const& settings) noexcept;

} // namespace playback::exporting
