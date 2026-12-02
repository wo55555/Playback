#pragma once

// Internal implementation header — include only from 26.50+ ScreenHooks*.cpp variant TUs.

#include "playback/game/variants/screen/ScreenHooksCommon.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/gui/GuiData.h"

namespace playback::game::variants {

namespace {

LL_TYPE_INSTANCE_HOOK(
    PlaybackForcedGuiScaleHook,
    ll::memory::HookPriority::Lowest,
    GuiData,
    &GuiData::calculateGuiScale,
    float,
    ::Vec2 const&                  totalScreenSize,
    ::Vec2 const&                  safeZone,
    ::cg::math::Rect<float> const& clientViewportModifiers
) {
    if (float const forced = detail::consumeForcedGuiScale(); forced > 0.0f) return forced;
    return origin(totalScreenSize, safeZone, clientViewportModifiers);
}

} // namespace

bool supportsGuiScaleHook() noexcept { return true; }

bool installGuiScaleHook() { return PlaybackForcedGuiScaleHook::hook() == 0; }

bool uninstallGuiScaleHook() { return PlaybackForcedGuiScaleHook::unhook(); }

} // namespace playback::game::variants
