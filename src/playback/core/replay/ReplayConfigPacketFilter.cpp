#include "playback/core/replay/ReplayConfigPacketFilter.h"

#include "playback/packet/PacketLifecycle.h"

#include <xxhash.h>

namespace playback::core::replay {

void ReplayConfigPacketFilter::reset() noexcept {
    mSkipCurrentSnapshotConfig = false;
    mAppliedHashes.clear();
    mUnknownPacketIdSet.clear();
    mUnknownPacketIds.clear();
}

void ReplayConfigPacketFilter::setSkipCurrentSnapshotConfig(bool skip) noexcept { mSkipCurrentSnapshotConfig = skip; }

bool ReplayConfigPacketFilter::skipCurrentSnapshotConfig() const noexcept { return mSkipCurrentSnapshotConfig; }

ConfigPacketDecision ReplayConfigPacketFilter::evaluate(uint16_t packetId, std::string_view payload) {
    if (mSkipCurrentSnapshotConfig) {
        return ConfigPacketDecision::SkipSnapshotSuppressed;
    }

    // A newer recorder may classify as configuration a packet this build still treats as timeline; skip it.
    auto const semantics = packet::describePacketLifecycle(packetId);
    if (!semantics.isConfiguration()) {
        if (mUnknownPacketIdSet.insert(packetId).second) {
            mUnknownPacketIds.push_back(packetId);
        }
        return ConfigPacketDecision::SkipNonConfig;
    }

    uint64_t const payloadHash = payload.empty() ? XXH3_64bits("", 0) : XXH3_64bits(payload.data(), payload.size());

    auto const applied = mAppliedHashes.find(packetId);
    if (!semantics.shouldReplayEverySnapshot() && applied != mAppliedHashes.end() && applied->second == payloadHash) {
        return ConfigPacketDecision::SkipDuplicate;
    }

    mAppliedHashes.insert_or_assign(packetId, payloadHash);
    return ConfigPacketDecision::Apply;
}

void ReplayConfigPacketFilter::recordApplied(uint16_t packetId, std::string_view payload) {
    uint64_t const payloadHash = payload.empty() ? XXH3_64bits("", 0) : XXH3_64bits(payload.data(), payload.size());
    mAppliedHashes.insert_or_assign(packetId, payloadHash);
}

void ReplayConfigPacketFilter::eraseApplied(uint16_t packetId) noexcept { mAppliedHashes.erase(packetId); }

bool ReplayConfigPacketFilter::markUnknownSeen(uint16_t packetId) {
    if (mUnknownPacketIdSet.insert(packetId).second) {
        mUnknownPacketIds.push_back(packetId);
        return true;
    }
    return false;
}

std::size_t ReplayConfigPacketFilter::appliedCount() const noexcept { return mAppliedHashes.size(); }

std::vector<uint16_t> ReplayConfigPacketFilter::unknownPacketIds() const { return mUnknownPacketIds; }

} // namespace playback::core::replay
