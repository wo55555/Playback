#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketLifecycle.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace playback::core::recording {

enum class ConfigurationRetentionClass : uint8_t { ProtectedHandshake, RequiredRegistry, LatestState, Sequence };

struct ConfigurationStorePolicy {
    std::size_t maxTotalPackets{512u};
    std::size_t maxProtectedPackets{64u};
    std::size_t maxRequiredRegistryPackets{64u};
    std::size_t maxSequencePackets{256u};
};

struct ConfigurationStoreStats {
    uint64_t evictedSequence{0};
    uint64_t evictedLatest{0};
    uint64_t rejectedProtectedOverflow{0};
    uint64_t rejectedRegistryOverflow{0};
};

[[nodiscard]] ConfigurationRetentionClass
classifyConfigurationRetention(uint16_t packetId, packet::PacketLifecycleSemantics const& semantics) noexcept;

class ConfigurationPacketStore {
public:
    void                                         clear() noexcept;
    void                                         erase(uint16_t packetId);
    [[nodiscard]] ConfigurationStoreStats const& stats() const noexcept { return mStats; }
    bool                                         observe(
                                                uint16_t                                packetId,
                                                std::string                             payload,
                                                packet::PacketLifecycleSemantics const& semantics,
                                                ConfigurationStorePolicy const&         policy = {}
                                            );
    bool observe(
        uint16_t                packetId,
        std::string             payload,
        bool                    startsEpoch,
        std::optional<uint16_t> supersedes,
        bool                    keepsSequence,
        std::size_t             maxPackets          = 0,
        bool                    protectFromEviction = false
    );

    [[nodiscard]] bool contains(uint16_t packetId) const noexcept { return mIndices.contains(packetId); }
    [[nodiscard]] std::vector<core::format::SerializedPacket> const& packets() const noexcept { return mPackets; }
    [[nodiscard]] std::size_t                                        size() const noexcept { return mPackets.size(); }
    [[nodiscard]] bool                                               empty() const noexcept { return mPackets.empty(); }

private:
    bool retain(
        uint16_t                        packetId,
        std::string                     payload,
        ConfigurationRetentionClass     retention,
        ConfigurationStorePolicy const& policy,
        bool                            legacyProtectedFallback = false
    );
    void rebuildIndices();

    std::vector<core::format::SerializedPacket> mPackets;
    std::vector<ConfigurationRetentionClass>    mClasses;
    ConfigurationStoreStats                     mStats;
    std::unordered_map<uint16_t, std::size_t>   mIndices;
};

} // namespace playback::core::recording
