#pragma once

#include "ll/api/service/Bedrock.h"
#include "ll/api/service/TargetedBedrock.h"

namespace playback::game {

// Live client instance (UI, local player, level renderer, options).
[[nodiscard]] inline auto clientInstance() { return ll::service::getClientInstance(); }

// Client-side world level (MultiPlayerLevel on client builds).
// Never substitute serverLevel() for client world queries or chunk/entity mutations.
[[nodiscard]] inline auto clientLevel() { return ll::service::getMultiPlayerLevel(); }

// Integrated server world level (only valid when hosting/replaying a local world).
[[nodiscard]] inline auto serverLevel() { return ll::service::getLevel(); }

// Integrated server network handler (only valid when hosting/replaying a local world).
[[nodiscard]] inline auto serverNetworkHandler() { return ll::service::getServerNetworkHandler(); }

} // namespace playback::game
