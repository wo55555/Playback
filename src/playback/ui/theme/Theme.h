#pragma once

#include "playback/core/ui/ThemeSpec.h"

namespace playback::ui {

void applyTheme(core::ui::ThemeSpec const& spec);

[[nodiscard]] core::ui::Rgba8 resolveColorRole(
    core::ui::ColorScheme const& colors,
    core::ui::ColorRole          role
) noexcept;

[[nodiscard]] core::ui::Rgba8 resolveOnColorRole(
    core::ui::ColorScheme const& colors,
    core::ui::ColorRole          role
) noexcept;

[[nodiscard]] core::ui::Rgba8 resolveColorRole(core::ui::ColorRole role) noexcept;

[[nodiscard]] core::ui::Rgba8 resolveOnColorRole(core::ui::ColorRole role) noexcept;

} // namespace playback::ui
