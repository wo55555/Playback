#include "playback/platform/windows/replay/WindowsNativeWorldLaunch.h"

#include "playback/core/replay/ReplayReloadState.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"
#include "playback/ports/PortLogger.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/gui/SceneType.h"
#include "mc/client/gui/screens/interfaces/ISceneStack.h"
#include "mc/deps/core/file/Path.h"
#include "mc/world/level/storage/ILevelListCache.h"

#include <Windows.h>
#include <uuid.h>

#include <algorithm>
#include <exception>
#include <system_error>
#include <type_traits>

namespace playback::platform::windows::replay {

namespace {

// A prefix alone is not proof that a directory belongs to Playback.
bool validReplayId(std::string_view id) {
    constexpr std::string_view shortPrefix = "pb_replay_";
    auto const                 prefix = id.starts_with(shortPrefix) ? shortPrefix : core::replay::replayWorldIdPrefix();
    if (!id.starts_with(prefix)) return false;
    auto const suffix = id.substr(prefix.size());
    auto const uuid   = uuids::uuid::from_string(suffix);
    return uuid && uuids::to_string(*uuid) == suffix;
}

bool requestDeletion(auto& cache, std::string const& id) {
    if constexpr (std::is_same_v<decltype(cache.deleteLevel(id)), bool>) {
        return cache.deleteLevel(id);
    } else {
        cache.deleteLevel(id);
        return true; // Completion is verified against both cache and disk on subsequent ticks.
    }
}

} // namespace

void WindowsNativeWorldLaunch::sweepOrphanWorldsIfIdle() {
    if (mContext.sessionActive || hasPendingReload() || isReplayWorldCleanupPending()) return;
    tryFinalizeWorldCleanup();
}

bool WindowsNativeWorldLaunch::schedulePendingReload(
    std::filesystem::path const& filePath,
    int                          restoreTick,
    std::string*                 error
) {
    if (filePath.empty()) {
        if (error) *error = "Cannot schedule pending reload: replay file path is empty";
        return false;
    }
    mPendingReload                 = PendingReloadState{filePath, {}, {}};
    mPendingRestoreTickAfterReload = std::max(0, restoreTick);
    ports::portLogger()
        .debug("Scheduled in-place reload of replay {} (restoreTick={})", filePath, *mPendingRestoreTickAfterReload);
    return true;
}

bool WindowsNativeWorldLaunch::hasPendingReload() const noexcept { return mPendingReload.has_value(); }

void WindowsNativeWorldLaunch::tickWorldLaunch() { tryFinalizeWorldCleanup(); }

void WindowsNativeWorldLaunch::tryFinalizeWorldCleanup() {
    // Check deadlines before every readiness gate, including a missing client or worlds root.
    auto const now   = Clock::now();
    auto const state = mCleanupState.load(std::memory_order_acquire);
    if (state != CleanupState::None && now >= mCleanupDeadline) {
        deferWorldCleanup(state == CleanupState::WaitingForExit ? "leave timed out" : "deletion timed out");
        return;
    }
    if (state == CleanupState::None && mPendingReload) {
        auto& since = mPendingReload->cleanupFinishedAt;
        if (!since) since = now;
        if (now - *since >= std::chrono::milliseconds(core::replay::kPendingReloadTimeoutMs)) {
            ports::portLogger().error("Aborting pending replay reload: client or menu did not become ready");
            clearPendingReloadState();
            return;
        }
    }

    auto client = game::clientInstance();
    if (!client || !client->isLeaveGameDone() || client->hasLevel() || client->isWorldActive()) return;

    auto& minecraft = client->getMinecraftGame_DEPRECATED();
    if (minecraft.isInServer() || minecraft.getServerInstance()) return;

    if (state == CleanupState::None) {
        if (tryStartPendingReload(*client) || hasPendingReload()) return;
        if (mContext.sessionActive || now < mNextOrphanSweep || !mContext.replayLevelId().empty()) return;
    } else if (state == CleanupState::WaitingForExit) {
        mContext.joined = false;
        setCleanupState(CleanupState::ReadyToDelete);
    }

    try {
        advanceWorldDeletion(*client);
    } catch (std::exception const& e) {
        deferWorldCleanup(e.what());
    } catch (...) {
        deferWorldCleanup("world cache operation failed");
    }
    if (!isReplayWorldCleanupPending()) (void)tryStartPendingReload(*client);
}

void WindowsNativeWorldLaunch::advanceWorldDeletion(ClientInstance& client) {
    auto&      minecraft      = client.getMinecraftGame_DEPRECATED();
    auto&      cache          = minecraft.getLevelListCache();
    auto       basePathBuffer = cache.getBasePath();
    auto const worldsPath     = std::filesystem::path(basePathBuffer.get());
    if (worldsPath.empty()) return;

    auto levelId = mContext.replayLevelId();
    if (!isReplayWorldCleanupPending()) {
        auto const now = Clock::now();
        std::erase_if(mDeferredWorlds, [now](auto const& entry) { return entry.second <= now; });
        // A timed-out launch may still create its directory after this scan finishes.
        mNextOrphanSweep = (Clock::time_point::max)();
        for (auto const& entry : mDeferredWorlds) mNextOrphanSweep = std::min(mNextOrphanSweep, entry.second);
        std::error_code                     ec;
        std::filesystem::directory_iterator it(worldsPath, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            auto const  name = it->path().filename().u8string();
            std::string candidate(reinterpret_cast<char const*>(name.data()), name.size());
            if (!validReplayId(candidate) || mDeferredWorlds.contains(candidate)) continue;
            levelId = std::move(candidate);
            break;
        }
        if (ec) {
            deferWorldCleanup(ec.message());
            return;
        }
        if (levelId.empty()) return;
        ports::portLogger().debug("Found orphaned replay world {}; scheduling removal", levelId);
        mContext.setReplayLevelId(levelId);
        setCleanupState(CleanupState::ReadyToDelete);
    }

    if (!validReplayId(levelId)) {
        deferWorldCleanup("invalid replay world id");
        return;
    }

    // Reject junctions as well as symbolic links before handing a directory to the game.
    auto const worldPath       = worldsPath / levelId;
    auto const attributes      = GetFileAttributesW(worldPath.c_str());
    bool const worldFilesExist = attributes != INVALID_FILE_ATTRIBUTES;
    if (!worldFilesExist) {
        auto const error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
            deferWorldCleanup(std::error_code(static_cast<int>(error), std::system_category()).message());
            return;
        }
    } else if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        deferWorldCleanup("unsafe replay world directory");
        return;
    }
    if (!cache.hasLevelWithId(levelId) && !worldFilesExist) {
        ports::portLogger().debug("Removed replay world {}", levelId);
        finishWorldCleanup();
        return;
    }

    if (mCleanupState == CleanupState::ReadyToDelete) {
        ports::portLogger().debug("Removing replay world {}", levelId);
        setCleanupState(CleanupState::DeleteIssued);
        if (!requestDeletion(cache, levelId)) deferWorldCleanup("delete request rejected");
    }
}

bool WindowsNativeWorldLaunch::isReplayWorldCleanupPending() const noexcept {
    return mCleanupState.load(std::memory_order_acquire) != CleanupState::None;
}

void WindowsNativeWorldLaunch::setCleanupState(CleanupState state) noexcept {
    // Dispatching the async delete consumes the same budget as waiting for the cache.
    if (state == CleanupState::WaitingForExit) mCleanupDeadline = Clock::now() + kLeaveTimeout;
    if (state == CleanupState::ReadyToDelete) mCleanupDeadline = Clock::now() + kDeleteTimeout;
    if (state == CleanupState::None) mCleanupDeadline = {};
    mCleanupState.store(state, std::memory_order_release);
    mContext.cleanupPending.store(state != CleanupState::None, std::memory_order_release);
}

void WindowsNativeWorldLaunch::deferWorldCleanup(std::string_view reason) {
    auto const retryAt = Clock::now() + kOrphanRetryDelay;
    if (!isReplayWorldCleanupPending()) {
        mNextOrphanSweep = retryAt;
        ports::portLogger().error("Deferring replay world scan: {}", reason);
        return;
    }
    auto const id = mContext.replayLevelId();
    mDeferredWorlds.insert_or_assign(id, retryAt);
    ports::portLogger().error("Deferring cleanup of replay world {} to a later idle sweep: {}", id, reason);
    finishWorldCleanup();
}

void WindowsNativeWorldLaunch::finishWorldCleanup() {
    releaseReplayResourcePacks();
    // Leave the queued reload in place so session reset retains its restore tick.
    resetForSessionEnd();
    mContext.setReplayLevelId({});
    mNextOrphanSweep = {};
    if (mPendingReload) mPendingReload->cleanupFinishedAt = Clock::now();
    setCleanupState(CleanupState::None);
}

void WindowsNativeWorldLaunch::clearPendingReloadState() noexcept {
    mPendingReload.reset();
    mPendingRestoreTickAfterReload.reset();
}

bool WindowsNativeWorldLaunch::tryStartPendingReload(ClientInstance& client) {
    if (!mPendingReload || mContext.sessionActive || isReplayWorldCleanupPending()
        || !mContext.replayLevelId().empty()) {
        return false;
    }

    auto const now = std::chrono::steady_clock::now();
    bool const blocking =
        client.isShowingLoadingScreen() || client.isShowingProgressScreen() || client.isShowingWorldProgressScreen();

    auto const   holder = client.getCurrentSceneStack();
    ISceneStack* stack  = holder.get();
    auto const   scene  = static_cast<uint32_t>(client.getTopSceneType());
    bool         modelReady;
    {
        std::scoped_lock lock(mContext.stateMutex);
        modelReady = !mContext.screenModel.expired();
    }
    using namespace std::chrono;
    core::replay::PendingReloadInputs const inputs{
        .showingBlockingScreen = blocking,
        .onStartMenu           = (scene & static_cast<uint32_t>(ui::SceneType::StartMenuScene)) != 0,
        .startMenuOnStack      = stack && stack->isOnSceneStack(ui::SceneType::StartMenuScene),
        .scheduledPopCount     = stack ? stack->getScheduledPopCount() : 0,
        .screenModelReady      = modelReady,
        .popRateLimited        = mPendingReload->lastPopAt
                       && now - *mPendingReload->lastPopAt < milliseconds(core::replay::kPendingReloadPopCooldownMs),
        .elapsedMs = duration_cast<milliseconds>(now - mPendingReload->cleanupFinishedAt.value_or(now)).count(),
    };
    switch (core::replay::evaluatePendingReload(inputs)) {
    case core::replay::PendingReloadAction::PopToStartMenu:
        mPendingReload->lastPopAt = now;
        ports::portLogger().info("Returning to start menu to complete replay reload (topScene=0x{:x})", scene);
        stack->popScreensBackTo(ui::SceneType::StartMenuScene);
        return false;
    case core::replay::PendingReloadAction::StartReplay: {
        auto path = std::move(mPendingReload->replayPath);
        mPendingReload.reset();
        auto* session = playback::replay::tryActiveReplaySession();
        if (!session || !session->start(path)) mPendingRestoreTickAfterReload.reset();
        return true;
    }
    case core::replay::PendingReloadAction::AbortTimeout:
        ports::portLogger().error(
            "Aborting pending replay reload after timeout (topScene=0x{:x}, startMenuOnStack={}, "
            "screenModelExpired={})",
            scene,
            inputs.startMenuOnStack,
            !modelReady
        );
        clearPendingReloadState();
        return false;
    case core::replay::PendingReloadAction::Wait:
        return false;
    }
    return false;
}

} // namespace playback::platform::windows::replay
