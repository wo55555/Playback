#include "ReplayActionHandlers.h"

#include "playback/CompatApi.h"
#include "playback/core/format/ModDataCodec.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/replay/ReplaySessionInternal.h"

#include <cstdint>
#include <memory>
#include <string_view>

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
        for (auto const& entry : *entries) {
            session.mModDataRouter.registerChannel(entry);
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
            auto const routed = session.mModDataRouter.resolveBaseline(entry, localActorId);
            if (!routed) continue;
            registry.deliverModRecord(
                routed->channelName,
                routed->kind,
                routed->version,
                static_cast<int64_t>(session.mCurrentTick),
                routed->actorRuntimeId,
                flags,
                routed->payload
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

        int64_t const liveRecordedPlayerId = session.getRecordedPlayerRuntimeId();
        int64_t const localActorId         = liveRecordedPlayerId != 0
                                               ? liveRecordedPlayerId
                                               : static_cast<int64_t>(record::RecordedPlayerRuntimeIdValue);
        auto const    routed               = session.mModDataRouter.resolveRecord(*entry, localActorId);
        if (!routed) return;
        uint32_t const flags = session.isInSeekBulkCatchUp() ? PLAYBACK_RECORD_CATCH_UP : PLAYBACK_RECORD_NONE;
        integration::ModDataRegistry::instance().deliverModRecord(
            routed->channelName,
            routed->kind,
            routed->version,
            static_cast<int64_t>(session.mCurrentTick),
            routed->actorRuntimeId,
            flags,
            routed->payload
        );
    }
};

void registerModDataActionHandlers(action::ActionHandlerRegistry& registry) {
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::ModChannelDictActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::ModStateBaselineActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::ModDataActionHandler>());
}

} // namespace playback::replay
