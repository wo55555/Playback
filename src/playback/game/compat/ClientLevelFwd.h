#pragma once

#include "playback/generated/SdkExports.h"

#include <chrono>

#if PLAYBACK_SDK_HAS_MC_CLIENT_LEVEL
class ClientLevel;
#else
class MultiPlayerLevel;
#endif

class Level;
class LevelData;
class TaskGroup;

namespace playback::game::compat {

#if PLAYBACK_SDK_HAS_MC_CLIENT_LEVEL
using ClientLevelT = ClientLevel;
#else
using ClientLevelT = MultiPlayerLevel;
#endif

} // namespace playback::game::compat
