#pragma once

#include "playback/game/HookGroup.h"

#include <vector>

class BlockPos;
class BlockSource;
class LevelChunk;

namespace playback::game::variants {

void appendWeatherHookSlots(std::vector<HookSlot>& slots);

[[nodiscard]] ::BlockPos resolveTopRainBlockPos(::BlockSource& region, ::LevelChunk& chunk, ::BlockPos const& pos);

} // namespace playback::game::variants
