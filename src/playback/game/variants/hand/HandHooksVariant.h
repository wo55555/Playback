#pragma once

#include "playback/game/HookGroup.h"

#include <vector>

class BaseActorRenderContext;
class ItemInHandRenderer;
class Player;

namespace playback::game::variants {

struct HandHookCallbacks {
    bool (*hasSubjectPlayer)(){};
    Player& (*handPlayer)(Player& player){};
    void (*withRenderFirstPerson)(
        ItemInHandRenderer&     renderer,
        BaseActorRenderContext& context,
        bool                    guardObserverHandRenderer,
        void (*invokeOrigin)(void*),
        void* userData
    ){};
    void (*withObserverHandRenderer)(
        BaseActorRenderContext& context,
        Player&                 player,
        void (*invokeOrigin)(void*),
        void* userData
    ){};
};

void setHandHookCallbacks(HandHookCallbacks const* callbacks) noexcept;

void appendHandHookSlots(std::vector<HookSlot>& slots);

} // namespace playback::game::variants
