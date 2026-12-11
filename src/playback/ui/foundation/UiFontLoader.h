#pragma once

#include "playback/core/ui/UiFontPlan.h"

struct ImGuiIO;

namespace playback::ui {

void loadReplayUiFonts(ImGuiIO& io, float baseFontSize);
void applyUiFontPlan(ImGuiIO& io, core::ui::UiFontPlan const& plan);

} // namespace playback::ui
