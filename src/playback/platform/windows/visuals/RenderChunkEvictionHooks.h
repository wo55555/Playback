#pragma once

#include "playback/game/HookGroup.h"

#include <vector>

namespace playback::visuals {

void appendRenderChunkEvictionHookSlots(std::vector<game::HookSlot>& slots);

} // namespace playback::visuals
