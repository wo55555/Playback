#include "playback/replay/ReplaySession.h"

#include "playback/CompatApi.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/replay/ReplaySessionInternal.h"

#include <cstdint>
#include <span>

namespace playback::replay {

void ReplaySession::onModChannelDict(std::span<core::format::ModChannelDictEntry const> entries) {
    for (auto const& entry : entries) {
        mModDataRouter.registerChannel(entry);
    }
}

void ReplaySession::onModStateBaseline(std::span<core::format::ModDataEntry const> entries) {
    uint32_t const flags = PLAYBACK_RECORD_BASELINE | (isInSeekBulkCatchUp() ? PLAYBACK_RECORD_CATCH_UP : 0u);
    int64_t const  liveRecordedPlayerId = getRecordedPlayerRuntimeId();
    int64_t const  localActorId =
        liveRecordedPlayerId != 0 ? liveRecordedPlayerId : static_cast<int64_t>(record::RecordedPlayerRuntimeIdValue);
    auto& registry = integration::ModDataRegistry::instance();
    for (auto const& entry : entries) {
        auto const routed = mModDataRouter.resolveBaseline(entry, localActorId);
        if (!routed) continue;
        registry.deliverModRecord(
            routed->channelName,
            routed->kind,
            routed->version,
            static_cast<int64_t>(mCurrentTick),
            routed->actorRuntimeId,
            flags,
            routed->payload
        );
    }
}

void ReplaySession::onModData(core::format::ModDataEntry const& entry) {
    int64_t const liveRecordedPlayerId = getRecordedPlayerRuntimeId();
    int64_t const localActorId =
        liveRecordedPlayerId != 0 ? liveRecordedPlayerId : static_cast<int64_t>(record::RecordedPlayerRuntimeIdValue);
    auto const routed = mModDataRouter.resolveRecord(entry, localActorId);
    if (!routed) return;
    uint32_t const flags = isInSeekBulkCatchUp() ? PLAYBACK_RECORD_CATCH_UP : PLAYBACK_RECORD_NONE;
    integration::ModDataRegistry::instance().deliverModRecord(
        routed->channelName,
        routed->kind,
        routed->version,
        static_cast<int64_t>(mCurrentTick),
        routed->actorRuntimeId,
        flags,
        routed->payload
    );
}

} // namespace playback::replay
