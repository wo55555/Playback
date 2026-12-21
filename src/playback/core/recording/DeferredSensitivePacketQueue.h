#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketCodec.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <vector>

namespace playback::core::recording {

struct SensitivePacketStats {
    uint64_t deferredCount{0};
    uint64_t flushedRemappedCount{0};
    uint64_t flushedRemoteCount{0};
    uint64_t droppedOverflowCount{0};
    uint64_t droppedUnresolvedCount{0};
    uint64_t droppedFailedCount{0};
};

enum class SensitivePacketDecision : uint8_t { PassThrough, Remapped, Deferred, Drop };

class DeferredSensitivePacketQueue {
public:
    static constexpr std::size_t kDefaultMaxPackets = 512;
    static constexpr std::size_t kDefaultMaxBytes   = 4u * 1024u * 1024u;

    explicit DeferredSensitivePacketQueue(
        std::size_t maxPackets = kDefaultMaxPackets,
        std::size_t maxBytes   = kDefaultMaxBytes
    ) noexcept;

    [[nodiscard]] SensitivePacketDecision processIncoming(
        uint16_t                           packetId,
        std::string&                       payload,
        std::optional<uint32_t>            serializationMode,
        protocol::LocalPlayerRemapSpec const& spec,
        std::optional<int32_t>                    stagedDimensionId = std::nullopt,
        protocol::NativeLocalPlayerRemapFn const& nativeRemap = {}
    );
    void drainResolved(
        protocol::LocalPlayerRemapSpec const&           spec,
        std::vector<core::format::SerializedPacket>& outReady,
        protocol::NativeLocalPlayerRemapFn const&    nativeRemap = {}
    );
    void        promoteStagedDimension(int32_t confirmedDimensionId);
    std::size_t discardStagedDimension(std::optional<int32_t> onlyDimensionId = std::nullopt);
    std::size_t dropAllUnresolved();
    void        clearAndResetStats() noexcept;

    [[nodiscard]] SensitivePacketStats stats() const noexcept { return mStats; }
    [[nodiscard]] std::size_t          pendingCount() const noexcept { return mQueue.size(); }
    [[nodiscard]] std::size_t          pendingBytes() const noexcept { return mQueuedBytes; }

private:
    struct Entry {
        uint16_t                packetId;
        std::string             payload;
        std::optional<uint32_t> serializationMode;
        std::optional<int32_t>  stagedDimensionId;
    };

    std::size_t          mMaxPackets;
    std::size_t          mMaxBytes;
    std::deque<Entry>    mQueue;
    std::size_t          mQueuedBytes{0};
    SensitivePacketStats mStats;
};

} // namespace playback::core::recording
