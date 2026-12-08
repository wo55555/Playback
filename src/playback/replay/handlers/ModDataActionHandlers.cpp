#include "ReplayActionHandlers.h"

#include "playback/CompatApi.h"
#include "playback/core/format/ModDataCodec.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/replay/ReplaySessionInternal.h"

#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>

namespace playback::replay {

class ReplaySessionActionAccess::ModChannelDictActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::ModChannelDict; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        auto       entries   = core::format::readModChannelDict(data);
        bool const fullyRead = (data.mReadPointer == data.getWritePointer());
        data.mReadPointer    = data.getWritePointer();
        if (!entries || !fullyRead) {
            session.recordDroppedFrames();
            return;
        }
        for (auto& entry : *entries) {
            uint16_t const id = entry.channelId;
            session.mChunkModChannels.insert_or_assign(id, std::move(entry));
        }
    }
};

class ReplaySessionActionAccess::ModStateBaselineActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::ModStateBaseline; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        auto       entries   = core::format::readModStateBaseline(data);
        bool const fullyRead = (data.mReadPointer == data.getWritePointer());
        data.mReadPointer    = data.getWritePointer();
        if (!entries || !fullyRead) {
            session.recordDroppedFrames();
            return;
        }

        uint32_t const flags =
            PLAYBACK_RECORD_BASELINE | (session.isInSeekBulkCatchUp() ? PLAYBACK_RECORD_CATCH_UP : 0u);
        int64_t const liveRecordedPlayerId = session.getRecordedPlayerRuntimeId();
        int64_t const localActorId         = liveRecordedPlayerId != 0
                                               ? liveRecordedPlayerId
                                               : static_cast<int64_t>(record::RecordedPlayerRuntimeIdValue);
        auto&         registry             = integration::ModDataRegistry::instance();
        for (auto const& entry : *entries) {
            auto const it = session.mChunkModChannels.find(entry.channelId);
            if (it == session.mChunkModChannels.end()) continue;
            auto const&   channel = it->second;
            int64_t const actorId = entry.isLocalPlayer ? localActorId : entry.actorRuntimeId;
            registry.deliverModRecord(
                channel.name,
                channel.kind,
                channel.version,
                static_cast<int64_t>(session.mCurrentTick),
                actorId,
                flags,
                entry.payload
            );
        }
    }
};

class ReplaySessionActionAccess::ModDataActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::ModData; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        auto       entry     = core::format::readModData(data);
        bool const fullyRead = (data.mReadPointer == data.getWritePointer());
        data.mReadPointer    = data.getWritePointer();
        if (!entry || !fullyRead) {
            session.recordDroppedFrames();
            return;
        }

        auto const it = session.mChunkModChannels.find(entry->channelId);
        if (it == session.mChunkModChannels.end()) return;
        auto const& channel = it->second;
        int64_t     actorId = entry->actorRuntimeId;
        if (entry->isLocalPlayer) {
            int64_t const liveRecordedPlayerId = session.getRecordedPlayerRuntimeId();
            actorId                            = liveRecordedPlayerId != 0 ? liveRecordedPlayerId
                                                                           : static_cast<int64_t>(record::RecordedPlayerRuntimeIdValue);
        }
        uint32_t const flags = session.isInSeekBulkCatchUp() ? PLAYBACK_RECORD_CATCH_UP : PLAYBACK_RECORD_NONE;
        integration::ModDataRegistry::instance().deliverModRecord(
            channel.name,
            channel.kind,
            channel.version,
            static_cast<int64_t>(session.mCurrentTick),
            actorId,
            flags,
            entry->payload
        );
    }
};

void registerModDataActionHandlers(action::ActionHandlerRegistry& registry) {
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::ModChannelDictActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::ModStateBaselineActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::ModDataActionHandler>());
}

} // namespace playback::replay
