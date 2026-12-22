#pragma once
#include "playback/game/System.h"
#include "playback/game/caps/WorldTypes.h"

#include <string_view>

namespace playback::game::world {
[[nodiscard]] Result<WorldSample> sampleWorld(Context&, WorldGuard);
[[nodiscard]] Result<BlockPickResult> pickBlock(Context&, WorldGuard, Vec3 start, Vec3 end);

[[nodiscard]] Result<std::vector<ColumnKey>> enumerateLoadedColumns(Context&, WorldGuard, ColumnKey center,
                                                                   std::int32_t radius);
[[nodiscard]] Result<ColumnState> readColumnState(Context&, WorldGuard, ColumnKey);
[[nodiscard]] Result<SerializedColumn> serializeColumn(Context&, WorldGuard, ColumnKey, bool persistent);

[[nodiscard]] Status applyLevelChunk(Context&, WorldGuard, std::string_view payload);
[[nodiscard]] Status applySubChunk(Context&, WorldGuard, std::string_view payload);
[[nodiscard]] Status notifySubChunkLoaded(Context&, WorldGuard, ColumnKey, std::int8_t absoluteY);
[[nodiscard]] Status markChunkDirty(Context&, WorldGuard, ColumnKey);
[[nodiscard]] Result<ColumnLease> retainColumn(Context&, WorldGuard, ColumnKey);
[[nodiscard]] Status releaseColumn(Context&, ColumnLease const&);
}
