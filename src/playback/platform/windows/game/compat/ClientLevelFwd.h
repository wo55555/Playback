#pragma once

#include <chrono>

#if __has_include("mc/client/multiplayer/ClientLevel.h")
class ClientLevel;
#else
class MultiPlayerLevel;
#endif

class Level;
class LevelData;
class TaskGroup;

namespace playback::game::compat {

#if __has_include("mc/client/multiplayer/ClientLevel.h")
using ClientLevelT = ClientLevel;
#else
using ClientLevelT = MultiPlayerLevel;
#endif

} // namespace playback::game::compat
