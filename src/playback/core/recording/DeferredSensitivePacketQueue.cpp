#include "playback/core/recording/DeferredSensitivePacketQueue.h"

#include "playback/core/recording/LocalPlayerRemap.h"

#include <utility>

namespace playback::core::recording {

DeferredSensitivePacketQueue::DeferredSensitivePacketQueue(std::size_t maxPackets, std::size_t maxBytes) noexcept
: mMaxPackets(maxPackets),
  mMaxBytes(maxBytes) {}

SensitivePacketDecision DeferredSensitivePacketQueue::processIncoming(
    uint16_t                           packetId,
    std::string&                       payload,
    std::optional<uint32_t>            serializationMode,
    protocol::LocalPlayerRemapSpec const& spec,
    std::optional<int32_t>                    stagedDimensionId,
    protocol::NativeLocalPlayerRemapFn const& nativeRemap
) {
    using Status = protocol::LocalPlayerRemapStatus;
    if (!isLocalPlayerRemapPacket(packetId)) return SensitivePacketDecision::PassThrough;

    auto remap = protocol::remapLocalPlayerPacket(packetId, payload, spec, serializationMode, nativeRemap);
    switch (remap.status) {
    case Status::NotApplicable:
    case Status::NotMatched:
        return SensitivePacketDecision::PassThrough;
    case Status::Remapped:
        payload = std::move(remap.payload);
        return SensitivePacketDecision::Remapped;
    case Status::Failed:
    case Status::Unsupported:
        ++mStats.droppedFailedCount;
        return SensitivePacketDecision::Drop;
    case Status::SourceUnresolved:
        break;
    }

    if (payload.size() > mMaxBytes || mMaxPackets == 0) {
        ++mStats.droppedOverflowCount;
        return SensitivePacketDecision::Drop;
    }
    while (mQueue.size() >= mMaxPackets || mQueuedBytes > mMaxBytes - payload.size()) {
        mQueuedBytes -= mQueue.front().payload.size();
        mQueue.pop_front();
        ++mStats.droppedOverflowCount;
    }
    mQueue.push_back({packetId, std::move(payload), serializationMode, stagedDimensionId});
    mQueuedBytes += mQueue.back().payload.size();
    ++mStats.deferredCount;
    return SensitivePacketDecision::Deferred;
}

void DeferredSensitivePacketQueue::drainResolved(
    protocol::LocalPlayerRemapSpec const&           spec,
    std::vector<core::format::SerializedPacket>& outReady,
    protocol::NativeLocalPlayerRemapFn const&    nativeRemap
) {
    using Status = protocol::LocalPlayerRemapStatus;
    for (auto it = mQueue.begin(); it != mQueue.end();) {
        if (it->stagedDimensionId.has_value()) {
            ++it;
            continue;
        }
        auto const bytes = it->payload.size();
        auto remap = protocol::remapLocalPlayerPacket(
            it->packetId, it->payload, spec, it->serializationMode, nativeRemap
        );
        switch (remap.status) {
        case Status::Remapped:
            outReady.push_back({it->packetId, std::move(remap.payload)});
            ++mStats.flushedRemappedCount;
            break;
        case Status::NotApplicable:
        case Status::NotMatched:
            outReady.push_back({it->packetId, std::move(it->payload)});
            ++mStats.flushedRemoteCount;
            break;
        case Status::SourceUnresolved:
            ++it;
            continue;
        case Status::Failed:
        case Status::Unsupported:
            ++mStats.droppedFailedCount;
            break;
        }
        mQueuedBytes -= bytes;
        it            = mQueue.erase(it);
    }
}

void DeferredSensitivePacketQueue::promoteStagedDimension(int32_t confirmedDimensionId) {
    for (auto& entry : mQueue) {
        if (entry.stagedDimensionId == confirmedDimensionId) entry.stagedDimensionId.reset();
    }
    discardStagedDimension();
}

std::size_t DeferredSensitivePacketQueue::discardStagedDimension(std::optional<int32_t> onlyDimensionId) {
    auto const removed             = std::erase_if(mQueue, [&](Entry const& entry) {
        if (!entry.stagedDimensionId || (onlyDimensionId && entry.stagedDimensionId != onlyDimensionId)) return false;
        mQueuedBytes -= entry.payload.size();
        return true;
    });
    mStats.droppedUnresolvedCount += removed;
    return removed;
}

std::size_t DeferredSensitivePacketQueue::dropAllUnresolved() {
    auto const count               = mQueue.size();
    mStats.droppedUnresolvedCount += count;
    mQueue.clear();
    mQueuedBytes = 0;
    return count;
}

void DeferredSensitivePacketQueue::clearAndResetStats() noexcept {
    mQueue.clear();
    mQueuedBytes = 0;
    mStats       = {};
}

} // namespace playback::core::recording
