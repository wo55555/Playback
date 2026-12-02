#include "playback/game/variants/client/ClientHooksCommon.h"

#include "mc/client/renderer/BaseActorRenderContext.h"
#include "mc/client/renderer/actor/ActorRenderDispatcher.h"
#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/world/actor/Actor.h"

namespace playback::game::variants {

PLAYBACK_DEFINE_CLIENT_HOOK_CALLBACK_SETTERS()
PLAYBACK_DEFINE_CLIENT_UPDATE_1ARG_HOOK()
PLAYBACK_DEFINE_TIMER_ADVANCE_TIME_NOOP_HOOK()
PLAYBACK_DEFINE_ACTOR_RENDER_POS_ROT_HOOK()
PLAYBACK_DEFINE_FOV_WITHOUT_GAMEPLAY_LEVEL_RENDERER_HOOK()
PLAYBACK_DEFINE_VIEW_RENDER_OBJECT_MOVE_HOOK()

} // namespace playback::game::variants
