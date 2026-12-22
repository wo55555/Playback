#pragma once

#include "playback/Playback.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"

#include <vector>

namespace playback::platform::android {

struct NativeUiCallbacks;
[[nodiscard]] NativeUiCallbacks makeHudCallbacks();
void resetHudOverlay();
void updateHudOverlay(Playback&, game::SessionState const&);
void drawHudOverlay(int width, int height, float scale);
[[nodiscard]] bool isOverlayModalActive() noexcept;
[[nodiscard]] std::vector<core::ui::RectF> collectOverlayHitRects();

} // namespace playback::platform::android
