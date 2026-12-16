#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace playback::core::recording {

class ConfigurationPacketStore {
public:
    void clear() noexcept;
    void erase(uint16_t packetId);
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
    void appendPacket(uint16_t packetId, std::string payload, std::size_t maxPackets, bool protectFromEviction);
    void rebuildIndices();

    std::vector<core::format::SerializedPacket> mPackets;
    std::vector<uint8_t>                        mProtected;
    std::unordered_map<uint16_t, std::size_t>   mIndices;
};

} // namespace playback::core::recording
