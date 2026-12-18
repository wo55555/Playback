#include "WindowsChunkMutationBarrier.h"

#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"
#include "playback/utils/Log.h"

#include "ll/api/memory/Hook.h"

#include "mc/deps/core/threading/TaskGroup.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/dimension/Dimension.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace playback::platform::windows::recording {

namespace {

constexpr std::string_view InsertTaskGroupName = "SubChunk Insert Task Group";

struct InsertGroupBinding {
    game::compat::ClientLevelT* level{};
    SubChunkManager*            manager{};
    TaskGroup*                  group{};
    std::thread::id             clientThread{};

    bool operator==(InsertGroupBinding const&) const = default;
};

struct BarrierState {
    std::timed_mutex            captureMutex;
    std::mutex                  bindingMutex;
    InsertGroupBinding          binding;
    game::compat::ClientLevelT* activeLevel{};
    TaskGroup*                  pendingInsertGroup{};
    game::compat::ClientLevelT* pendingInsertGroupLevel{};
    bool                        discoveryHookInstalled{};
};

BarrierState& barrierState() {
    static BarrierState state;
    return state;
}

thread_local game::compat::ClientLevelT* tickBoundaryLevel{};
// Nonzero while this thread holds captureMutex. Draining chunk tasks can re-enter level join.
thread_local int captureHoldDepth{};

void endCaptureHold() noexcept {
    --captureHoldDepth;
    barrierState().captureMutex.unlock();
}

game::compat::ClientLevelT* getCurrentLevel() {
    auto level = playback::game::clientLevel();
    return level ? game::compat::asClientLevel(*level) : nullptr;
}

void** vtableOf(IBackgroundTaskOwner* owner) noexcept { return *reinterpret_cast<void***>(owner); }

void** findTaskGroupVtable(game::compat::ClientLevelT& level) {
    void** vtable{};
    level.forEachDimension([&vtable](Dimension& dimension) {
        for (auto* group : {dimension.mChunkGenTaskGroup.get(), dimension.mTaskGroup.get()}) {
            if (!vtable && group) vtable = vtableOf(group);
        }
        return true;
    });
    return vtable;
}

TaskGroup* findCurrentInsertGroup(game::compat::ClientLevelT& level) {
    auto* owner = TaskGroup::getCurrentTaskGroup();
    if (!owner) return nullptr;

    auto* taskGroupVtable = findTaskGroupVtable(level);
    if (!taskGroupVtable || vtableOf(owner) != taskGroupVtable) return nullptr;

    auto* group = static_cast<TaskGroup*>(owner);
    if (group->mName.get() != InsertTaskGroupName) return nullptr;
    return group;
}

void publishInsertGroup(game::compat::ClientLevelT& level, SubChunkManager& manager, TaskGroup& group) {
    auto&           state = barrierState();
    std::lock_guard lock(state.bindingMutex);
    if (!state.discoveryHookInstalled || state.activeLevel != &level) return;

    state.binding = {&level, &manager, &group, std::this_thread::get_id()};
    if (state.pendingInsertGroup == &group) {
        state.pendingInsertGroup      = nullptr;
        state.pendingInsertGroupLevel = nullptr;
    }
}

void recordTaskGroupConstruction(TaskGroup& group, bool insertGroupName) {
    if (!insertGroupName) return;

    auto*           currentLevel = getCurrentLevel();
    auto&           state        = barrierState();
    std::lock_guard lock(state.bindingMutex);
    if (!state.discoveryHookInstalled || (currentLevel && state.activeLevel && currentLevel != state.activeLevel)) {
        return;
    }
    if (group.mName.get() != InsertTaskGroupName) return;

    state.pendingInsertGroup      = &group;
    state.pendingInsertGroupLevel = currentLevel ? currentLevel : state.activeLevel;
}

bool publishPendingInsertGroup(BarrierState& state, game::compat::ClientLevelT& level, SubChunkManager* manager) {
    auto* group = state.pendingInsertGroup;
    if (!group) return false;
    if (state.pendingInsertGroupLevel && state.pendingInsertGroupLevel != &level) {
        state.pendingInsertGroup      = nullptr;
        state.pendingInsertGroupLevel = nullptr;
        return false;
    }
    if (!manager) return false;

    auto* taskGroupVtable = findTaskGroupVtable(level);
    if (!taskGroupVtable) return false;
    if (vtableOf(group) != taskGroupVtable || group->mName.get() != InsertTaskGroupName
        || group->getState() != TaskGroupState::Running) {
        state.pendingInsertGroup      = nullptr;
        state.pendingInsertGroupLevel = nullptr;
        return false;
    }

    state.binding                 = {&level, manager, group, std::this_thread::get_id()};
    state.pendingInsertGroup      = nullptr;
    state.pendingInsertGroupLevel = nullptr;
    return true;
}

InsertGroupBinding readBinding() {
    auto&           state = barrierState();
    std::lock_guard lock(state.bindingMutex);
    if (!state.discoveryHookInstalled || state.binding.level != state.activeLevel) return {};
    return state.binding;
}

bool bindingMatches(InsertGroupBinding const& expected) {
    auto&           state = barrierState();
    std::lock_guard lock(state.bindingMutex);
    return state.discoveryHookInstalled && state.activeLevel == expected.level && state.binding == expected;
}

bool captureContextMatches(InsertGroupBinding const& binding) {
    if (tickBoundaryLevel != binding.level || getCurrentLevel() != binding.level
        || std::this_thread::get_id() != binding.clientThread || !bindingMatches(binding)) {
        return false;
    }

    auto manager = binding.level->getSubChunkManager();
    return manager && manager.get() == binding.manager;
}

bool collectTargetGroups(game::compat::ClientLevelT& level, TaskGroup& insertGroup, std::vector<TaskGroup*>& groups) {
    groups.clear();
    void** taskGroupVtable{};
    bool   valid = true;

    level.forEachDimension([&](Dimension& dimension) {
        for (auto* group : {dimension.mChunkGenTaskGroup.get(), dimension.mTaskGroup.get()}) {
            if (!group) {
                valid = false;
                continue;
            }

            auto* vtable = vtableOf(group);
            if (!taskGroupVtable) taskGroupVtable = vtable;
            if (vtable != taskGroupVtable) valid = false;
            if (std::ranges::find(groups, group) == groups.end()) groups.push_back(group);
        }
        return valid;
    });

    if (!valid || !taskGroupVtable || vtableOf(&insertGroup) != taskGroupVtable
        || insertGroup.mName.get() != InsertTaskGroupName) {
        return false;
    }

    if (std::ranges::find(groups, &insertGroup) == groups.end()) groups.push_back(&insertGroup);
    return true;
}

bool sameGroups(std::vector<TaskGroup*> const& lhs, std::vector<TaskGroup*> const& rhs) {
    return lhs.size() == rhs.size()
        && std::ranges::all_of(lhs, [&rhs](TaskGroup* group) { return std::ranges::find(rhs, group) != rhs.end(); });
}

bool groupsAreRunningAndEmpty(std::vector<TaskGroup*> const& groups) {
    return std::ranges::all_of(groups, [](TaskGroup* group) {
        return group->getState() == TaskGroupState::Running && group->isEmpty();
    });
}

bool drainTargetGroups(InsertGroupBinding const& binding, std::chrono::steady_clock::time_point deadline) {
    std::vector<TaskGroup*> groups;
    if (!collectTargetGroups(*binding.level, *binding.group, groups)) return false;

    auto* currentOwner = TaskGroup::getCurrentTaskGroup();
    if (std::ranges::any_of(groups, [currentOwner](TaskGroup* group) {
            return static_cast<IBackgroundTaskOwner*>(group) == currentOwner;
        })) {
        return false;
    }

    size_t quiescentPasses{};
    while (std::chrono::steady_clock::now() < deadline) {
        bool performedSync = false;
        for (auto* group : groups) {
            if (group->getState() != TaskGroupState::Running) return false;
            if (!group->isEmpty()) {
                performedSync = true;
                game::compat::drainTaskGroup(*group, deadline);
            }
            if (group->getState() != TaskGroupState::Running) return false;
        }

        if (!captureContextMatches(binding)) return false;

        std::vector<TaskGroup*> currentGroups;
        if (!collectTargetGroups(*binding.level, *binding.group, currentGroups) || !sameGroups(groups, currentGroups)) {
            return false;
        }
        if (groupsAreRunningAndEmpty(currentGroups)) {
            if (++quiescentPasses >= 2) return true;
        } else {
            quiescentPasses = 0;
        }

        if (!performedSync || quiescentPasses != 0) std::this_thread::yield();
    }
    return false;
}

LL_TYPE_INSTANCE_HOOK(
    WindowsChunkMutationBarrierDiscoveryHook,
    ll::memory::HookPriority::Normal,
    game::compat::ClientLevelT,
    &game::compat::ClientLevelT::_onSubChunkLoaded,
    void,
    ChunkSource& source,
    LevelChunk&  chunk,
    short        absoluteSubChunkIndex,
    bool         subChunkVisibilityChanged
) {
    auto manager = getSubChunkManager();
    if (auto* group = findCurrentInsertGroup(*this); group && manager) publishInsertGroup(*this, *manager, *group);
    origin(source, chunk, absoluteSubChunkIndex, subChunkVisibilityChanged);
}

LL_TYPE_INSTANCE_HOOK(
    WindowsChunkMutationBarrierTaskGroupConstructionHook,
    ll::memory::HookPriority::Normal,
    TaskGroup,
    &TaskGroup::$ctor,
    void*,
    WorkerPool& workers,
    Scheduler&  scheduler,
    std::string name
) {
    bool const insertGroupName = name == InsertTaskGroupName;
    auto*      result          = origin(workers, scheduler, std::move(name));
    recordTaskGroupConstruction(*this, insertGroupName);
    return result;
}

} // namespace

ChunkMutationBarrier::TickBoundaryGuard::TickBoundaryGuard(game::compat::ClientLevelT& level) noexcept
: mPreviousLevel(std::exchange(tickBoundaryLevel, &level)) {}

ChunkMutationBarrier::TickBoundaryGuard::~TickBoundaryGuard() noexcept { tickBoundaryLevel = mPreviousLevel; }

ChunkMutationBarrier::TickBoundaryGuard
ChunkMutationBarrier::enterTickBoundary(game::compat::ClientLevelT& level) noexcept {
    return TickBoundaryGuard(level);
}

ChunkMutationBarrier::CaptureGuard::CaptureGuard(bool acquired, std::chrono::steady_clock::duration waited) noexcept
: mAcquired(acquired),
  mWaited(waited) {}

ChunkMutationBarrier::CaptureGuard::~CaptureGuard() noexcept { release(); }

void ChunkMutationBarrier::CaptureGuard::release() noexcept {
    if (!mAcquired) return;

    endCaptureHold();
    mAcquired = false;
}

ChunkMutationBarrier::CaptureGuard ChunkMutationBarrier::capture(std::chrono::milliseconds timeout) {
    auto& state    = barrierState();
    auto  started  = std::chrono::steady_clock::now();
    auto  deadline = started + timeout;

    auto failed = [&] { return CaptureGuard(false, std::chrono::steady_clock::now() - started); };
    if (!tickBoundaryLevel) return failed();
    if (!state.captureMutex.try_lock_until(deadline)) return failed();
    ++captureHoldDepth;

    auto binding = readBinding();
    if (!binding.level || !binding.manager || !binding.group || !captureContextMatches(binding)
        || !drainTargetGroups(binding, deadline)) {
        endCaptureHold();
        return failed();
    }

    return {true, std::chrono::steady_clock::now() - started};
}

void ChunkMutationBarrier::setActiveLevel(game::compat::ClientLevelT* level) {
    auto&            state = barrierState();
    SubChunkManager* manager{};
    if (level) {
        auto currentManager = level->getSubChunkManager();
        manager             = currentManager.get();
    }

    std::unique_lock captureLock(state.captureMutex, std::defer_lock);
    if (captureHoldDepth == 0) captureLock.lock();
    std::lock_guard bindingLock(state.bindingMutex);

    if (state.activeLevel != level) {
        state.activeLevel = level;
        state.binding     = {};

        if (!level || (state.pendingInsertGroupLevel && state.pendingInsertGroupLevel != level)) {
            state.pendingInsertGroup      = nullptr;
            state.pendingInsertGroupLevel = nullptr;
        }
    }

    if (!level) {
        state.binding                 = {};
        state.pendingInsertGroup      = nullptr;
        state.pendingInsertGroupLevel = nullptr;
        return;
    }

    if (state.binding.level == level && state.binding.manager == manager) {
        state.binding.clientThread = std::this_thread::get_id();
        if (state.pendingInsertGroup == state.binding.group) {
            state.pendingInsertGroup      = nullptr;
            state.pendingInsertGroupLevel = nullptr;
        }
    } else {
        state.binding = {};
    }

    if (!state.binding.level) publishPendingInsertGroup(state, *level, manager);
}

bool hookChunkMutationBarrier(bool enable) {
    auto&            state = barrierState();
    std::unique_lock captureLock(state.captureMutex);

    struct HookState {
        bool taskGroupConstruction{};
        bool subChunkLoaded{};
    };
    static HookState hooks;

    auto allInstalled  = [&] { return hooks.taskGroupConstruction && hooks.subChunkLoaded; };
    auto noneInstalled = [&] { return !hooks.taskGroupConstruction && !hooks.subChunkLoaded; };
    auto installAll    = [&] {
        if (!hooks.taskGroupConstruction) {
            hooks.taskGroupConstruction = WindowsChunkMutationBarrierTaskGroupConstructionHook::hook() == 0;
        }
        if (!hooks.taskGroupConstruction) return false;
        if (!hooks.subChunkLoaded) hooks.subChunkLoaded = WindowsChunkMutationBarrierDiscoveryHook::hook() == 0;
        return hooks.subChunkLoaded;
    };
    auto removeAll = [&] {
        if (hooks.subChunkLoaded && WindowsChunkMutationBarrierDiscoveryHook::unhook()) hooks.subChunkLoaded = false;
        if (hooks.taskGroupConstruction && WindowsChunkMutationBarrierTaskGroupConstructionHook::unhook()) {
            hooks.taskGroupConstruction = false;
        }
        return noneInstalled();
    };

    if (enable) {
        {
            std::lock_guard bindingLock(state.bindingMutex);
            if (allInstalled() && state.discoveryHookInstalled) return true;

            state.binding                 = {};
            state.activeLevel             = getCurrentLevel();
            state.pendingInsertGroup      = nullptr;
            state.pendingInsertGroupLevel = nullptr;
            state.discoveryHookInstalled  = true;
        }
        if (!installAll()) {
            bool const removed = removeAll();
            {
                std::lock_guard bindingLock(state.bindingMutex);
                state.discoveryHookInstalled  = false;
                state.binding                 = {};
                state.activeLevel             = nullptr;
                state.pendingInsertGroup      = nullptr;
                state.pendingInsertGroupLevel = nullptr;
            }
            captureLock.unlock();
            playback::log::error(
                game::activeContext(),
                "Failed to install chunk mutation barrier hooks (rollback succeeded: {})",
                removed
            );
            return false;
        }
        return true;
    }

    InsertGroupBinding          previousBinding;
    game::compat::ClientLevelT* previousActiveLevel{};
    TaskGroup*                  previousPendingInsertGroup{};
    game::compat::ClientLevelT* previousPendingInsertGroupLevel{};
    {
        std::lock_guard bindingLock(state.bindingMutex);
        if (noneInstalled() && !state.discoveryHookInstalled) return true;

        previousBinding                 = state.binding;
        previousActiveLevel             = state.activeLevel;
        previousPendingInsertGroup      = state.pendingInsertGroup;
        previousPendingInsertGroupLevel = state.pendingInsertGroupLevel;
        state.discoveryHookInstalled    = false;
        state.binding                   = {};
        state.activeLevel               = nullptr;
        state.pendingInsertGroup        = nullptr;
        state.pendingInsertGroupLevel   = nullptr;
    }
    if (!removeAll()) {
        bool const restored = installAll();
        if (restored) {
            std::lock_guard bindingLock(state.bindingMutex);
            state.discoveryHookInstalled  = true;
            state.binding                 = previousBinding;
            state.activeLevel             = previousActiveLevel;
            state.pendingInsertGroup      = previousPendingInsertGroup;
            state.pendingInsertGroupLevel = previousPendingInsertGroupLevel;
        }
        captureLock.unlock();
        playback::log::error(
            game::activeContext(),
            "Failed to remove chunk mutation barrier hooks (rollback succeeded: {})",
            restored
        );
        return false;
    }
    return true;
}

} // namespace playback::platform::windows::recording
