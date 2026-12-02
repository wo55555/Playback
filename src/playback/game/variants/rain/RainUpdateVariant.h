#pragma once

#include "playback/game/HookGroup.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/biome/Biome.h"
#include "mc/world/level/biome/registry/BiomeRegistry.h"
#include "mc/world/level/dimension/Dimension.h"

#include <vector>

namespace playback::game::variants {

void appendRainUpdateHookSlots(std::vector<HookSlot>& slots);

[[nodiscard]] inline ::Biome const* findRainCapableBiome(::Level const& level) noexcept {
    auto const& registry = level.getBiomeRegistry();
    if (auto const* plains = registry.lookupByName("plains"); plains && plains->mRain) {
        return plains;
    }
    if (auto const* forest = registry.lookupByName("forest"); forest && forest->mRain) {
        return forest;
    }
    for (auto const* biome : registry.getBiomesInDimension(DimensionType{0})) {
        if (biome && biome->mRain) return biome;
    }
    return nullptr;
}

template <typename OriginFn>
[[nodiscard]] inline ::LevelRendererCamera::RainState runRainUpdateWithOverride(
    ::LevelRendererCamera& camera,
    OriginFn&&             callOrigin
) {
    bool const                 active = visuals::isReplayWorldEnvActive();
    visuals::ReplayWeatherMode mode   = active ? visuals::activeWeatherMode() : visuals::ReplayWeatherMode::Recorded;
    auto                       state  = [&]() -> ::LevelRendererCamera::RainState {
        if (active && mode != visuals::ReplayWeatherMode::Recorded && !visuals::isInTickRain()) {
            ::Biome const* fallback = nullptr;
            if (auto* dim = camera.mDimension; dim && dim->mHasWeather) {
                fallback = findRainCapableBiome(camera.mLevel);
            }
            visuals::RainBiomeScope scope{fallback};
            return callOrigin();
        }
        return callOrigin();
    }();
    if (active && visuals::isRainSuppressedMode(mode)) {
        state.mRainCount      = 0;
        state.mRainPosSamples = 0;
        state.mRainSplashParticles->clear();
        state.mSmokeParticles->clear();
    }
    return state;
}

} // namespace playback::game::variants
