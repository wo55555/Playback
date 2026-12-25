#pragma once

#include "playback/platform/windows/game/compat/ClientLevelFwd.h"

#if __has_include("mc/client/multiplayer/ClientLevel.h")
#include "mc/client/multiplayer/ClientLevel.h"
#else
#include "mc/client/multiplayer/MultiPlayerLevel.h"
#endif

#include "mc/deps/core/threading/TaskGroup.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/storage/LevelData.h"

#include <chrono>
#include <thread>

namespace playback::game::compat {

[[nodiscard]] inline ClientLevelT* asClientLevel(Level& level) {
#if __has_include("mc/client/multiplayer/ClientLevel.h")
    return level.asClientLevel();
#else
    return level.asMultiPlayerLevel();
#endif
}

inline void incrementLevelTick(LevelData& levelData) {
    // 26.10 and 26.51+ do not export LevelData::incrementTick; advance the underlying tick counter directly.
    ++levelData.mCurrentTick->tickID;
}

[[nodiscard]] bool isDaylightCycleLocked(LevelData const& levelData);

inline void drainTaskGroup(TaskGroup& group, std::chrono::steady_clock::time_point deadline) {
    // Works uniformly across 26.10..26.60+ without relying on TaskGroup::sync_DEPRECATED_ASK_TOMMO (removed in 26.51).
    while (group.getState() == TaskGroupState::Running && !group.isEmpty()
           && std::chrono::steady_clock::now() < deadline) {
        group.processCoroutines();
        std::this_thread::yield();
    }
}

} // namespace playback::game::compat
