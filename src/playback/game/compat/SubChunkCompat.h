#pragma once

#include "mc/network/packet/SubChunkPacket.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"

namespace playback::game::compat {

template <class EntryT>
[[nodiscard]] inline bool isSerializedSubChunkEmpty(EntryT const& entry) {
    auto const& serialized = *entry.mSerializedSubChunk;
    if constexpr (requires { serialized.has_value(); }) {
        return !serialized.has_value() || serialized->empty();
    } else {
        return serialized.empty();
    }
}

void               clearBlockEntitiesInSubChunk(::LevelChunk& chunk, short absY, ::BlockSource& region);
[[nodiscard]] bool subChunkNeedsAirReset(::SubChunk const& sc, ::Block const& airBlock);
void               resetSubChunkToAir(::SubChunk* sc, ::Block const* airBlock);
void               touchSubChunkDirtyTicks(::SubChunk& sc);
void               fireBlockSourceAreaChanged(::BlockSource& region, ::BlockPos const& minPos, ::BlockPos const& maxPos);

} // namespace playback::game::compat
