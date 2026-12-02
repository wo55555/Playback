#pragma once

#include "playback/game/HookGroup.h"

#include <vector>

namespace playback::game::variants {

void appendRenderChunkEvictionHookSlots(std::vector<HookSlot>& slots);

} // namespace playback::game::variants
