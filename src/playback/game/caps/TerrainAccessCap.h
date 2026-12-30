#pragma once
#include "playback/game/System.h"
#include "playback/game/caps/WorldTypes.h"

#include <cstdint>
#include <optional>
#include <string_view>

namespace playback::game {
enum class SubChunkResidency { Unknown, Resident, Missing };
struct SubChunkPresence {
    SubChunkResidency   state{SubChunkResidency::Unknown};
    bool                columnMissing{}; // Only true for a successful lookup returning no column.
    std::optional<bool> sectionReady{}; // Opening requires a settled section; residency alone allows NeedsRequest.
    bool                needsRequest{}; // True when native subchunk state is NeedsRequest (2), even if blocks are resident.
};

class ITerrainAccessCap {
public:
    virtual ~ITerrainAccessCap() = default;
    [[nodiscard]] virtual Result<WorldSample> sampleWorld(WorldGuard) = 0;
    [[nodiscard]] virtual Result<BlockPickResult> pickBlock(WorldGuard, Vec3 start, Vec3 end) = 0;
    [[nodiscard]] virtual Result<std::vector<ColumnKey>> enumerateLoadedColumns(WorldGuard, ColumnKey center, std::int32_t radius) = 0;
    [[nodiscard]] virtual Result<ColumnState> readColumnState(WorldGuard, ColumnKey) = 0;
    [[nodiscard]] virtual Result<bool> isColumnReadyForInjection(WorldGuard, ColumnKey) = 0;
    [[nodiscard]] virtual SubChunkPresence readSubChunkPresence(WorldGuard, ColumnKey, std::int8_t) = 0;
    [[nodiscard]] virtual Result<SerializedColumn> serializeColumn(WorldGuard, ColumnKey, bool persistent) = 0;
    [[nodiscard]] virtual Status applyLevelChunk(WorldGuard, std::string_view payload) = 0;
    [[nodiscard]] virtual Status applySubChunk(WorldGuard, std::string_view payload) = 0;
    [[nodiscard]] virtual Status notifySubChunkLoaded(WorldGuard, ColumnKey, std::int8_t absoluteY) = 0;
    [[nodiscard]] virtual Status markChunkDirty(WorldGuard, ColumnKey) = 0;
    [[nodiscard]] virtual Result<ColumnLease> retainColumn(WorldGuard, ColumnKey) = 0;
    [[nodiscard]] virtual Status releaseColumn(ColumnLease const&) = 0;
    // nullopt means unknown or unsupported; false confirms absence.
    [[nodiscard]] virtual std::optional<bool> hasBlockEntity(WorldGuard, int /*x*/, int /*y*/, int /*z*/) = 0;
    [[nodiscard]] virtual std::optional<bool> hasPendingChunkLoads(WorldGuard) = 0;
    // Monotonic, platform-native render-chunk progress counter. Absolute values are not comparable across platforms.
    // Compare successive samples to distinguish ongoing async mesh activity from quiescence.
    // Returns std::nullopt when the platform's render-chunk hooks are unavailable.
    [[nodiscard]] virtual std::optional<uint64_t> terrainRenderProgress() const noexcept = 0;
};

[[nodiscard]] ITerrainAccessCap& terrainAccessCap(Context&) noexcept;

namespace world {
[[nodiscard]] inline std::optional<bool> hasBlockEntity(Context& ctx, WorldGuard guard, int x, int y, int z) {
    return terrainAccessCap(ctx).hasBlockEntity(guard, x, y, z);
}
[[nodiscard]] inline std::optional<bool> hasPendingChunkLoads(Context& ctx, WorldGuard guard) {
    return terrainAccessCap(ctx).hasPendingChunkLoads(guard);
}
[[nodiscard]] inline std::optional<uint64_t> terrainRenderProgress(Context& ctx) noexcept {
    return terrainAccessCap(ctx).terrainRenderProgress();
}
[[nodiscard]] inline Result<WorldSample> sampleWorld(Context& ctx, WorldGuard guard) {
    return terrainAccessCap(ctx).sampleWorld(guard);
}
[[nodiscard]] inline Result<BlockPickResult> pickBlock(Context& ctx, WorldGuard guard, Vec3 start, Vec3 end) {
    return terrainAccessCap(ctx).pickBlock(guard, start, end);
}
[[nodiscard]] inline Result<std::vector<ColumnKey>> enumerateLoadedColumns(
    Context& ctx, WorldGuard guard, ColumnKey center, std::int32_t radius
) {
    return terrainAccessCap(ctx).enumerateLoadedColumns(guard, center, radius);
}
[[nodiscard]] inline Result<ColumnState> readColumnState(Context& ctx, WorldGuard guard, ColumnKey key) {
    return terrainAccessCap(ctx).readColumnState(guard, key);
}
[[nodiscard]] inline Result<bool> isColumnReadyForInjection(Context& ctx, WorldGuard guard, ColumnKey key) {
    return terrainAccessCap(ctx).isColumnReadyForInjection(guard, key);
}
[[nodiscard]] inline SubChunkPresence readSubChunkPresence(Context& ctx, WorldGuard guard, ColumnKey key, std::int8_t y) {
    return terrainAccessCap(ctx).readSubChunkPresence(guard, key, y);
}
[[nodiscard]] inline Result<SerializedColumn> serializeColumn(Context& ctx, WorldGuard guard, ColumnKey key, bool persistent) {
    return terrainAccessCap(ctx).serializeColumn(guard, key, persistent);
}
[[nodiscard]] inline Status applyLevelChunk(Context& ctx, WorldGuard guard, std::string_view payload) {
    return terrainAccessCap(ctx).applyLevelChunk(guard, payload);
}
[[nodiscard]] inline Status applySubChunk(Context& ctx, WorldGuard guard, std::string_view payload) {
    return terrainAccessCap(ctx).applySubChunk(guard, payload);
}
[[nodiscard]] inline Status notifySubChunkLoaded(Context& ctx, WorldGuard guard, ColumnKey key, std::int8_t absoluteY) {
    return terrainAccessCap(ctx).notifySubChunkLoaded(guard, key, absoluteY);
}
[[nodiscard]] inline Status markChunkDirty(Context& ctx, WorldGuard guard, ColumnKey key) {
    return terrainAccessCap(ctx).markChunkDirty(guard, key);
}
[[nodiscard]] inline Result<ColumnLease> retainColumn(Context& ctx, WorldGuard guard, ColumnKey key) {
    return terrainAccessCap(ctx).retainColumn(guard, key);
}
[[nodiscard]] inline Status releaseColumn(Context& ctx, ColumnLease const& lease) {
    return terrainAccessCap(ctx).releaseColumn(lease);
}
}
}
