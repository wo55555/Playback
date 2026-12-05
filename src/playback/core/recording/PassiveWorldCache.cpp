#include "playback/core/recording/PassiveWorldCache.h"

#include "playback/core/format/PlaybackArchiveWriter.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/packet/PacketLifecycle.h"

#include <xxhash.h>

#include <utility>
#include <vector>

namespace playback::core::recording {

namespace {

template <typename Deque>
void evictOldestChunk(Deque& deque, std::unordered_set<uint64_t>& hashes, std::size_t& bytes) {
    auto const& oldest = deque.front();
    hashes.erase(oldest.hash);
    bytes -= oldest.payload.size();
    deque.pop_front();
}

template <typename Deque>
void insertDeduplicatedChunk(
    Deque&                        primaryDeque,
    std::unordered_set<uint64_t>& primaryHashes,
    std::size_t&                  primaryBytes,
    std::size_t                   maxPrimaryCount,
    Deque&                        secondaryDeque,
    std::unordered_set<uint64_t>& secondaryHashes,
    std::size_t&                  secondaryBytes,
    std::size_t                   maxTotalBytes,
    std::string                   payload
) {
    if (payload.size() > maxTotalBytes) {
        return;
    }

    uint64_t const hash = XXH3_64bits(payload.data(), payload.size());
    if (primaryHashes.contains(hash)) {
        return;
    }

    while (primaryDeque.size() >= maxPrimaryCount
           || (!primaryDeque.empty() && primaryBytes + secondaryBytes + payload.size() > maxTotalBytes)) {
        evictOldestChunk(primaryDeque, primaryHashes, primaryBytes);
    }
    while (!secondaryDeque.empty() && primaryBytes + secondaryBytes + payload.size() > maxTotalBytes) {
        evictOldestChunk(secondaryDeque, secondaryHashes, secondaryBytes);
    }

    primaryBytes += payload.size();
    primaryHashes.insert(hash);
    primaryDeque.push_back({hash, std::move(payload)});
}

} // namespace

void PassiveWorldCache::clear() noexcept {
    mConfigPackets.clear();
    mConfigPacketIndices.clear();
    mSetTimePacket.reset();
    mFullChunks.clear();
    mFullChunkHashes.clear();
    mFullChunkBytes = 0;
    mSubChunks.clear();
    mSubChunkHashes.clear();
    mSubChunkBytes = 0;
}

void PassiveWorldCache::observeConfigurationPacket(
    uint16_t                packetId,
    std::string             payload,
    bool                    startsEpoch,
    std::optional<uint16_t> supersedes,
    bool                    keepsSequence
) {
    if (startsEpoch) {
        clear();
    }
    if (supersedes.has_value()) {
        uint16_t const supersededId = *supersedes;
        std::erase_if(mConfigPackets, [supersededId](core::format::SerializedPacket const& entry) {
            return entry.packetId == supersededId;
        });
        mConfigPacketIndices.clear();
        for (std::size_t idx = 0; idx < mConfigPackets.size(); ++idx) {
            mConfigPacketIndices.insert_or_assign(mConfigPackets[idx].packetId, idx);
        }
    }

    if (auto const existing = mConfigPacketIndices.find(packetId); existing != mConfigPacketIndices.end()) {
        auto& cached = mConfigPackets[existing->second];
        if (cached.payload != payload) {
            if (keepsSequence) {
                if (mConfigPackets.size() < kMaxConfigPackets) {
                    mConfigPacketIndices.insert_or_assign(packetId, mConfigPackets.size());
                    mConfigPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
                }
            } else {
                cached.payload = std::move(payload);
            }
        }
    } else if (mConfigPackets.size() < kMaxConfigPackets) {
        mConfigPacketIndices.emplace(packetId, mConfigPackets.size());
        mConfigPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
    }
}

void PassiveWorldCache::observePacket(uint16_t packetId, std::string payload) {
    bool const isFullChunk = (packetId == core::protocol::PacketIds::FullChunkData);
    bool const isSubChunk  = (packetId == core::protocol::PacketIds::SubChunkPacket);
    bool const isSetTime   = (packetId == core::protocol::PacketIds::SetTime);
    auto const semantics   = packet::describePacketLifecycle(packetId);
    bool const isConfig    = semantics.isConfiguration();
    if (!isFullChunk && !isSubChunk && !isSetTime && !isConfig) {
        return;
    }

    if (isSetTime) {
        mSetTimePacket = core::format::SerializedPacket{packetId, std::move(payload)};
        return;
    }

    if (isConfig) {
        observeConfigurationPacket(
            packetId,
            std::move(payload),
            semantics.startsConfigurationEpoch,
            semantics.supersedes,
            semantics.keepsSequence()
        );
        return;
    }

    if (isFullChunk) {
        insertDeduplicatedChunk(
            mFullChunks,
            mFullChunkHashes,
            mFullChunkBytes,
            kMaxFullChunks,
            mSubChunks,
            mSubChunkHashes,
            mSubChunkBytes,
            kMaxChunkBytes,
            std::move(payload)
        );
        return;
    }

    insertDeduplicatedChunk(
        mSubChunks,
        mSubChunkHashes,
        mSubChunkBytes,
        kMaxSubChunks,
        mFullChunks,
        mFullChunkHashes,
        mFullChunkBytes,
        kMaxChunkBytes,
        std::move(payload)
    );
}

void PassiveWorldCache::seedWriter(
    core::format::PlaybackArchiveWriter& writer,
    std::size_t*                         outConfigs,
    std::size_t*                         outFullChunks,
    std::size_t*                         outSubChunks
) const {
    // Seed configuration and chunk entries before timeline packets so the writer places them in chunk 0's snapshot.
    for (auto const& cfg : mConfigPackets) {
        writer.recordPacket(cfg.packetId, cfg.payload);
    }
    for (auto const& entry : mFullChunks) {
        writer.recordPacket(core::protocol::PacketIds::FullChunkData, entry.payload);
    }
    for (auto const& entry : mSubChunks) {
        writer.recordPacket(core::protocol::PacketIds::SubChunkPacket, entry.payload);
    }
    if (mSetTimePacket.has_value()) {
        writer.recordPacket(mSetTimePacket->packetId, mSetTimePacket->payload);
    }

    if (outConfigs != nullptr) {
        *outConfigs = mConfigPackets.size();
    }
    if (outFullChunks != nullptr) {
        *outFullChunks = mFullChunks.size();
    }
    if (outSubChunks != nullptr) {
        *outSubChunks = mSubChunks.size();
    }
}

} // namespace playback::core::recording
