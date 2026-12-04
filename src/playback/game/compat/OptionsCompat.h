#pragma once

class ClientInstance;

namespace playback::game::compat {

struct EcoModeOptionState {
    bool available{};
    bool enabled{};
};

[[nodiscard]] bool isViewBobbingEnabled(ClientInstance const& client);

void forceFirstPersonViewPerspective(ClientInstance& client);

void wrapOptionsHideHud(ClientInstance& client, bool (*shouldForceHideHud)());
void unwrapOptionsHideHud();

[[nodiscard]] EcoModeOptionState queryEcoModeOption(ClientInstance& client);
[[nodiscard]] bool               setEcoModeOption(ClientInstance& client, bool enabled);
[[nodiscard]] bool               isSolidSkyRendererSupported(ClientInstance const& client);

} // namespace playback::game::compat
