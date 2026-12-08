#pragma once

#include "playback/action/Action.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/replay/ReplaySession.h"

namespace playback::replay {

class ReplaySessionActionHandler : public action::IActionHandler {
public:
    void handle(action::IActionContext& context, core::format::ByteBuffer& data) final {
        auto* session = dynamic_cast<ReplaySession*>(&context);
        if (session == nullptr) {
            context.fail("Replay action handler requires a ReplaySession context");
            return;
        }
        handleSession(*session, data);
    }

protected:
    virtual void handleSession(ReplaySession& session, core::format::ByteBuffer& data) = 0;
};

struct ReplaySessionActionAccess {
    class NextTickActionHandler;
    class SnapshotContextActionHandler;
    class LevelChunkCachedActionHandler;
    class SubChunkCachedActionHandler;
    class CreateLocalPlayerActionHandler;
    class ConfigurationPacketActionHandler;
    class GamePacketActionHandler;
    class MoveEntitiesActionHandler;
    class LocalCameraOffsetActionHandler;
    class LocalViewSamplesActionHandler;
    class MemorySoundActionHandler;
    class PersistentChunkCachedActionHandler;
    class PersistentBlockUpdateActionHandler;
    class PersistentItemUpdateActionHandler;
    class ModChannelDictActionHandler;
    class ModStateBaselineActionHandler;
    class ModDataActionHandler;
};

void registerTimelineAndChunkActionHandlers(action::ActionHandlerRegistry& registry);
void registerPacketActionHandlers(action::ActionHandlerRegistry& registry);
void registerEntityMovementActionHandlers(action::ActionHandlerRegistry& registry);
void registerCameraAndAudioActionHandlers(action::ActionHandlerRegistry& registry);
void registerPersistentWorldActionHandlers(action::ActionHandlerRegistry& registry);
void registerModDataActionHandlers(action::ActionHandlerRegistry& registry);

} // namespace playback::replay
