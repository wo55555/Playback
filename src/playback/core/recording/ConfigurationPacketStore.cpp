#include "playback/core/recording/ConfigurationPacketStore.h"

#include "playback/core/protocol/PacketIds.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <utility>

namespace playback::core::recording {

ConfigurationRetentionClass
classifyConfigurationRetention(uint16_t packetId, packet::PacketLifecycleSemantics const& semantics) noexcept {
    using enum ConfigurationRetentionClass;
    if (semantics.lifecycle == packet::PacketLifecycle::PreWorldHandshake) return ProtectedHandshake;
    switch (packetId) {
    case protocol::PacketIds::StartGame:
    case protocol::PacketIds::ItemRegistryPacket:
    case protocol::PacketIds::BiomeDefinitionList:
    case protocol::PacketIds::AvailableActorIDList:
    case protocol::PacketIds::CraftingData:
        return RequiredRegistry;
    default:
        return semantics.keepsSequence() ? Sequence : LatestState;
    }
}

void ConfigurationPacketStore::clear() noexcept {
    mPackets.clear();
    mClasses.clear();
    mStats = {};
    mIndices.clear();
}

void ConfigurationPacketStore::erase(uint16_t packetId) {
    std::size_t writeIdx = 0;
    for (std::size_t readIdx = 0; readIdx < mPackets.size(); ++readIdx) {
        if (mPackets[readIdx].packetId == packetId) {
            continue;
        }
        if (writeIdx != readIdx) {
            mPackets[writeIdx] = std::move(mPackets[readIdx]);
            mClasses[writeIdx] = mClasses[readIdx];
        }
        ++writeIdx;
    }
    if (writeIdx != mPackets.size()) {
        mPackets.resize(writeIdx);
        mClasses.resize(writeIdx);
        rebuildIndices();
    }
}

bool ConfigurationPacketStore::observe(
    uint16_t                                packetId,
    std::string                             payload,
    packet::PacketLifecycleSemantics const& semantics,
    ConfigurationStorePolicy const&         policy
) {
    if (semantics.startsConfigurationEpoch) clear();
    if (semantics.supersedes) erase(*semantics.supersedes);
    return retain(packetId, std::move(payload), classifyConfigurationRetention(packetId, semantics), policy);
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

    using enum ConfigurationRetentionClass;
    auto const cap       = maxPackets ? maxPackets : (std::numeric_limits<std::size_t>::max)();
    auto const retention = protectFromEviction ? ProtectedHandshake : (keepsSequence ? Sequence : LatestState);
    return retain(packetId, std::move(payload), retention, {cap, cap, cap, cap}, protectFromEviction);
}

bool ConfigurationPacketStore::retain(
    uint16_t                        packetId,
    std::string                     payload,
    ConfigurationRetentionClass     retention,
    ConfigurationStorePolicy const& policy,
    bool                            legacyProtectedFallback
) {
    using enum ConfigurationRetentionClass;
    if (auto const existing = mIndices.find(packetId); existing != mIndices.end()) {
        auto const idx = existing->second;
        if (retention != Sequence && mClasses[idx] != ProtectedHandshake && mClasses[idx] != RequiredRegistry) {
            mClasses[idx] = retention;
        }
        if (mPackets[idx].payload == payload) return false;
        if (retention != Sequence) {
            mPackets[idx].payload = std::move(payload);
            return true;
        }
    }

    auto const count = [&](ConfigurationRetentionClass kind) {
        return static_cast<std::size_t>(std::count(mClasses.begin(), mClasses.end(), kind));
    };
    auto const reject = [&] {
        if (retention == ProtectedHandshake) ++mStats.rejectedProtectedOverflow;
        if (retention == RequiredRegistry) ++mStats.rejectedRegistryOverflow;
        return false;
    };
    if ((!legacyProtectedFallback && retention == ProtectedHandshake
         && count(ProtectedHandshake) >= policy.maxProtectedPackets)
        || (retention == RequiredRegistry && count(RequiredRegistry) >= policy.maxRequiredRegistryPackets)
        || (retention == Sequence && policy.maxSequencePackets == 0)) {
        return reject();
    }
    if (size() >= policy.maxTotalPackets) {
        // Only the legacy protected overload permits rotating a full set of handshakes.
        auto const fixed = count(RequiredRegistry) + (legacyProtectedFallback ? 0u : count(ProtectedHandshake));
        if (fixed >= policy.maxTotalPackets) return reject();
    }

    auto       sequences = retention == Sequence ? count(Sequence) : 0u;
    auto const before    = size();
    while (size() >= policy.maxTotalPackets || (retention == Sequence && sequences >= policy.maxSequencePackets)) {
        auto victim = std::find(mClasses.begin(), mClasses.end(), Sequence);
        if (victim != mClasses.end()) {
            ++mStats.evictedSequence;
            if (retention == Sequence) --sequences;
        } else {
            victim = std::find(mClasses.begin(), mClasses.end(), LatestState);
            if (victim != mClasses.end()) ++mStats.evictedLatest;
            else victim = std::find(mClasses.begin(), mClasses.end(), ProtectedHandshake);
        }
        mPackets.erase(mPackets.begin() + (victim - mClasses.begin()));
        mClasses.erase(victim);
    }
    if (before != size()) rebuildIndices();
    mIndices.insert_or_assign(packetId, mPackets.size());
    mPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
    mClasses.push_back(retention);
    return true;
}

void ConfigurationPacketStore::rebuildIndices() {
    mIndices.clear();
    for (std::size_t index = 0; index < mPackets.size(); ++index) {
        mIndices.insert_or_assign(mPackets[index].packetId, index);
    }
}

} // namespace playback::core::recording
