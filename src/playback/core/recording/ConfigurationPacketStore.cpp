#include "playback/core/recording/ConfigurationPacketStore.h"

#include <cstddef>
#include <utility>

namespace playback::core::recording {

void ConfigurationPacketStore::clear() noexcept {
    mPackets.clear();
    mIndices.clear();
}

void ConfigurationPacketStore::erase(uint16_t packetId) {
    auto const erased = std::erase_if(mPackets, [packetId](core::format::SerializedPacket const& entry) {
        return entry.packetId == packetId;
    });
    if (erased > 0) {
        rebuildIndices();
    }
}

bool ConfigurationPacketStore::observe(
    uint16_t                packetId,
    std::string             payload,
    bool                    startsEpoch,
    std::optional<uint16_t> supersedes,
    bool                    keepsSequence,
    std::size_t             maxPackets
) {
    if (startsEpoch) {
        clear();
    }
    if (supersedes.has_value()) {
        erase(*supersedes);
    }

    if (auto const existing = mIndices.find(packetId); existing != mIndices.end()) {
        auto& cached = mPackets[existing->second];
        if (cached.payload == payload) {
            return false;
        }
        if (keepsSequence) {
            appendPacket(packetId, std::move(payload), maxPackets);
        } else {
            cached.payload = std::move(payload);
        }
        return true;
    }

    appendPacket(packetId, std::move(payload), maxPackets);
    return true;
}

void ConfigurationPacketStore::appendPacket(uint16_t packetId, std::string payload, std::size_t maxPackets) {
    if (maxPackets > 0 && mPackets.size() >= maxPackets) {
        std::size_t const toDrop = mPackets.size() - maxPackets + 1;
        mPackets.erase(mPackets.begin(), mPackets.begin() + static_cast<std::ptrdiff_t>(toDrop));
        mPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
        rebuildIndices();
        return;
    }

    mIndices.insert_or_assign(packetId, mPackets.size());
    mPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
}

void ConfigurationPacketStore::rebuildIndices() {
    mIndices.clear();
    for (std::size_t index = 0; index < mPackets.size(); ++index) {
        mIndices.insert_or_assign(mPackets[index].packetId, index);
    }
}

} // namespace playback::core::recording
