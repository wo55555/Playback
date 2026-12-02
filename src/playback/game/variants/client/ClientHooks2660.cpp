#include "playback/game/variants/client/ClientHooksCommon.h"

#include "mc/deps/vanilla_camera/CameraAPI.h"
#include "mc/util/Timer.h"

namespace playback::game::variants {

PLAYBACK_DEFINE_CLIENT_HOOK_CALLBACK_SETTERS()
PLAYBACK_DEFINE_CLIENT_UPDATE_2ARG_HOOK()
PLAYBACK_DEFINE_TIMER_ADVANCE_TIME_2ARG_HOOK()
PLAYBACK_DEFINE_ACTOR_RENDER_POS_ROT_NOOP_HOOK()
PLAYBACK_DEFINE_FOV_WITHOUT_GAMEPLAY_CAMERA_API_HOOK()
PLAYBACK_DEFINE_VIEW_RENDER_OBJECT_RETURN_SLOT_HOOK()

} // namespace playback::game::variants
