#pragma once

#include "playback/platform/windows/game/compat/DimensionCompat.h"
#include "playback/ports/NativeReplayPorts.h"

#include "mc/world/level/ChunkPos.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

class Dimension;
class LevelChunk;
class LevelChunkPacket;
class Packet;
class SubChunkPacket;

namespace playback::platform::windows::replay {

struct WindowsReplayContext;

class WindowsNativeChunkInjection final : public ports::INativeChunkInjection {
public:
    // Lifecycle, metadata, retention and hook dispatch.
    explicit WindowsNativeChunkInjection(WindowsReplayContext& context);
    // Detach callbacks before releasing retained SDK handles outside the state lock.
    ~WindowsNativeChunkInjection() override;

    [[nodiscard]] core::replay::LevelChunkPlanMeta
    decodeLevelChunkMeta(int index, std::string_view payload) const override;
    [[nodiscard]] core::replay::SubChunkPlanMeta decodeSubChunkMeta(int index, std::string_view payload) const override;

    [[nodiscard]] bool retainChunk(int32_t dimensionId, core::replay::ChunkColumnKey column) override;
    void               releaseChunk(int32_t dimensionId, core::replay::ChunkColumnKey column) override;
    void               releaseRetainedChunks() override;
    void               setNativeChunkSuppression(bool enabled) override;

    [[nodiscard]] ports::InjectionDrainStatus
    drainPendingInjection(std::optional<std::chrono::steady_clock::time_point> deadline, bool isExportSeek) override;
    [[nodiscard]] bool                           isReplaySettled() const override;
    [[nodiscard]] std::vector<CompletionReceipt> takeCompletionReceipts() override;
    void                                         resetForSnapshot() override;
    void                                         clearPendingInjectionQueues() override;
    [[nodiscard]] bool                           flushSeekLandingChunks() override;
    [[nodiscard]] bool                           chunkInjectionHoldsReplay() const noexcept override;

    void               onLevelChunkHandled(ChunkPos const& pos, Dimension const& dimension);
    [[nodiscard]] bool shouldIsolateChunkPackets() const noexcept;
    [[nodiscard]] bool shouldSuppressNativeChunk(ChunkPos const& pos, DimensionType dimId) const noexcept;

    void               attachToContext();
    void               detachFromContext();
    [[nodiscard]] bool prepareLevelChunkDispatch(Packet const& packet);
    void               rollbackLevelChunkDispatch(Packet const& packet);

    // Direct application of request-mode columns and subchunks.
    [[nodiscard]] ApplyResult applyRequestModeLevelChunkDirect(std::string_view payload) override;
    [[nodiscard]] ApplyResult applySubChunkDirect(std::string_view payload) override;

private:
    // Lifecycle and dispatch share one dimension-qualified column identity.
    struct ColumnKey {
        int32_t  dimensionId;
        ChunkPos pos;

        bool operator==(ColumnKey const&) const = default;
    };

    struct ColumnKeyHash {
        std::size_t operator()(ColumnKey const& key) const noexcept {
            auto const h = std::hash<ChunkPos>{}(key.pos);
            return h ^ (std::hash<int32_t>{}(key.dimensionId) + 0x9e3779b9u + (h << 6) + (h >> 2));
        }
    };

    using RetainedChunks = std::unordered_map<ColumnKey, std::shared_ptr<LevelChunk>, ColumnKeyHash>;
    // One generation-stamped entry per dispatch, including repeated sends of the same column.
    using PendingColumns = std::unordered_multimap<ColumnKey, uint64_t, ColumnKeyHash>;

    [[nodiscard]] static ColumnKey            columnKey(LevelChunkPacket const& packet) noexcept;
    [[nodiscard]] std::shared_ptr<LevelChunk> findLoadedChunk(ColumnKey const& key) const;

    WindowsReplayContext& mContext;
    std::atomic<bool>     mSuppressNativeChunks{false};

    // Guard all fields below with mMutex. Perform SDK calls and final chunk releases outside it.
    mutable std::mutex             mMutex;
    RetainedChunks                 mRetainedChunks;
    PendingColumns                 mPendingColumns;
    std::vector<CompletionReceipt> mCompletionReceipts;
    uint64_t                       mSnapshotGeneration{0};

    // Direct apply helpers operate on decoded SDK packets.
    [[nodiscard]] ApplyResult applyRequestModeLevelChunkData(LevelChunkPacket const& packet);
    [[nodiscard]] ApplyResult applySubChunkData(SubChunkPacket const& packet);
};

} // namespace playback::platform::windows::replay
