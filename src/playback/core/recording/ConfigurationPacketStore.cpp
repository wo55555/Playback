#include "playback/core/recording/ConfigurationPacketStore.h"

#include <cstddef>
#include <utility>

namespace playback::core::recording {

void ConfigurationPacketStore::clear() noexcept {
    mPackets.clear();
    mProtected.clear();
    mIndices.clear();
}

void ConfigurationPacketStore::erase(uint16_t packetId) {
    std::size_t writeIdx = 0;
    for (std::size_t readIdx = 0; readIdx < mPackets.size(); ++readIdx) {
        if (mPackets[readIdx].packetId == packetId) {
            continue;
        }
        if (writeIdx != readIdx) {
            mPackets[writeIdx]   = std::move(mPackets[readIdx]);
            mProtected[writeIdx] = mProtected[readIdx];
        }
        ++writeIdx;
    }
    if (writeIdx != mPackets.size()) {
        mPackets.resize(writeIdx);
        mProtected.resize(writeIdx);
        rebuildIndices();
    }
}

bool ConfigurationPacketStore::observe(
    uint16_t                packetId,
    std::string             payload,
    bool                    startsEpoch,
    std::optional<uint16_t> supersedes,
    bool                    keepsSequence,
    std::size_t             maxPackets,
    bool                    protectFromEviction
) {
    if (startsEpoch) {
        clear();
    }
    if (supersedes.has_value()) {
        erase(*supersedes);
    }

    if (auto const existing = mIndices.find(packetId); existing != mIndices.end()) {
        auto const idx    = existing->second;
        auto&      cached = mPackets[idx];
        if (cached.payload == payload) {
            mProtected[idx] = static_cast<uint8_t>(mProtected[idx] || protectFromEviction);
            return false;
        }
        if (keepsSequence) {
            appendPacket(packetId, std::move(payload), maxPackets, protectFromEviction);
        } else {
            cached.payload  = std::move(payload);
            mProtected[idx] = static_cast<uint8_t>(mProtected[idx] || protectFromEviction);
        }
        return true;
    }

    appendPacket(packetId, std::move(payload), maxPackets, protectFromEviction);
    return true;
}

void ConfigurationPacketStore::appendPacket(
    uint16_t    packetId,
    std::string payload,
    std::size_t maxPackets,
    bool        protectFromEviction
) {
    if (maxPackets > 0 && mPackets.size() >= maxPackets) {
        while (mPackets.size() >= maxPackets) {
            std::size_t victim = 0;
            for (std::size_t i = 0; i < mProtected.size(); ++i) {
                if (mProtected[i] == 0) {
                    victim = i;
                    break;
                }
            }
            mPackets.erase(mPackets.begin() + static_cast<std::ptrdiff_t>(victim));
            mProtected.erase(mProtected.begin() + static_cast<std::ptrdiff_t>(victim));
        }
        mPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
        mProtected.push_back(static_cast<uint8_t>(protectFromEviction));
        rebuildIndices();
        return;
    }

    mIndices.insert_or_assign(packetId, mPackets.size());
    mPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
    mProtected.push_back(static_cast<uint8_t>(protectFromEviction));
}

void ConfigurationPacketStore::rebuildIndices() {
    mIndices.clear();
    for (std::size_t index = 0; index < mPackets.size(); ++index) {
        mIndices.insert_or_assign(mPackets[index].packetId, index);
    }
}

} // namespace playback::core::recording
