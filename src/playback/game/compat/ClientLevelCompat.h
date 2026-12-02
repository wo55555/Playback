#pragma once

#include "playback/game/compat/ClientLevelFwd.h"

#if PLAYBACK_SDK_HAS_MC_CLIENT_LEVEL
#include "mc/client/multiplayer/ClientLevel.h"
#else
#include "mc/client/multiplayer/MultiPlayerLevel.h"
#endif

#include "mc/deps/core/threading/TaskGroup.h"
#include "mc/world/level/DaylightCycle.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/storage/LevelData.h"
#include "mc/world/level/storage/LevelDataValue.h"

#include <chrono>
#include <optional>
#include <thread>
#include <variant>

namespace playback::game::compat {

[[nodiscard]] inline ClientLevelT* asClientLevel(Level& level) {
#if PLAYBACK_SDK_HAS_MC_CLIENT_LEVEL
    return level.asClientLevel();
#else
    return level.asMultiPlayerLevel();
#endif
}

inline void incrementLevelTick(LevelData& levelData) {
    // 26.10 and 26.51+ do not export LevelData::incrementTick; advance the underlying tick counter directly.
    ++levelData.mCurrentTick->tickID;
}

[[nodiscard]] inline bool isDaylightCycleLocked(LevelData const& levelData) {
#if PLAYBACK_MC_CODE == 2620
    return levelData.isAlwaysDay() || levelData.getDaylightCycle() != DaylightCycle::Normal;
#else
    auto const findDaylightCycle = [](auto const& values) -> std::optional<DaylightCycle> {
        for (auto const& [key, entry] : values) {
            if (auto const* cycle = std::get_if<DaylightCycle>(&entry.mValue.get())) {
                return *cycle;
            }
        }
        return std::nullopt;
    };
    auto const          overrideCycle = findDaylightCycle(*levelData.mOverrides);
    DaylightCycle const daylightCycle =
        overrideCycle ? *overrideCycle : findDaylightCycle(*levelData.mValues).value_or(DaylightCycle::Normal);
    if (daylightCycle != DaylightCycle::Normal) return true;
#if PLAYBACK_MC_CODE == 2610
    return levelData.isAlwaysDay();
#else
    return false;
#endif
#endif
}

inline void drainTaskGroup(TaskGroup& group, std::chrono::steady_clock::time_point deadline) {
    // Works uniformly across 26.10..26.60+ without relying on TaskGroup::sync_DEPRECATED_ASK_TOMMO (removed in 26.51).
    while (group.getState() == TaskGroupState::Running && !group.isEmpty()
           && std::chrono::steady_clock::now() < deadline) {
        group.processCoroutines();
        std::this_thread::yield();
    }
}

} // namespace playback::game::compat
