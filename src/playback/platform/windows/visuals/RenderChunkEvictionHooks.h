#pragma once

#include "playback/platform/windows/game/HookGroup.h"

#include <vector>

namespace playback::visuals {

void appendRenderChunkEvictionHookSlots(std::vector<game::HookSlot>& slots);

} // namespace playback::visuals
