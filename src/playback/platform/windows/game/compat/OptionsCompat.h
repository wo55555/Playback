#pragma once

#include "playback/exporting/ExportEcoModeController.h"

class ClientInstance;

namespace playback::game::compat {

using playback::exporting::EcoModeOptionState;

[[nodiscard]] bool isViewBobbingEnabled(ClientInstance const& client);

void forceFirstPersonViewPerspective(ClientInstance& client);

[[nodiscard]] bool tryWrapOptionsHideHud(ClientInstance& client, bool (*shouldForceHideHud)());
[[nodiscard]] bool tryUnwrapOptionsHideHud();

void wrapOptionsHideHud(ClientInstance& client, bool (*shouldForceHideHud)());
void unwrapOptionsHideHud();

[[nodiscard]] EcoModeOptionState queryEcoModeOption(ClientInstance& client);
[[nodiscard]] bool               setEcoModeOption(ClientInstance& client, bool enabled);
[[nodiscard]] bool               isSolidSkyRendererSupported(ClientInstance const& client);

} // namespace playback::game::compat
