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

#include <uuid.h>

#include <algorithm>
#include <exception>
#include <system_error>

namespace playback::platform::windows::replay {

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
    auto client = game::clientInstance();
    if (!client || !client->isLeaveGameDone() || client->hasLevel() || client->isWorldActive()) return;

    auto& minecraft = client->getMinecraftGame_DEPRECATED();
    if (minecraft.isInServer() || minecraft.getServerInstance()) return;

    if (!isReplayWorldCleanupPending()) {
        if (tryStartPendingReload(*client) || hasPendingReload()) return;
        if (mContext.sessionActive || mOrphanReplayWorldsScanned || !mContext.replayLevelId().empty()) return;
    }

    auto&      cache          = minecraft.getLevelListCache();
    auto       basePathBuffer = cache.getBasePath();
    auto const worldsPath     = std::filesystem::path(basePathBuffer.get());
    if (worldsPath.empty()) return;

    // A prefix alone is not proof that a directory belongs to Playback.
    auto const validReplayId = [](std::string_view id) {
        constexpr std::string_view shortPrefix = "pb_replay_";
        auto const prefix = id.starts_with(shortPrefix) ? shortPrefix : core::replay::replayWorldIdPrefix();
        if (!id.starts_with(prefix)) return false;
        auto const suffix = id.substr(prefix.size());
        auto const uuid   = uuids::uuid::from_string(suffix);
        return uuid && uuids::to_string(*uuid) == suffix;
    };

    std::error_code ec;
    auto            levelId = mContext.replayLevelId();
    if (!isReplayWorldCleanupPending()) {
        std::filesystem::directory_iterator it(worldsPath, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            if (!it->is_directory(ec)) {
                if (ec) break;
                continue;
            }
            auto const  name = it->path().filename().u8string();
            std::string candidate(reinterpret_cast<char const*>(name.data()), name.size());
            if (!validReplayId(candidate)) continue;
            levelId = std::move(candidate);
            break;
        }
        if (ec) {
            if (mCleanupWaitTicks++ == 0) {
                ports::portLogger().error("Unable to scan for orphaned replay worlds: {}", ec.message());
            }
            return;
        }
        mCleanupWaitTicks = 0;
        if (levelId.empty()) {
            mOrphanReplayWorldsScanned = true;
            return;
        }
        ports::portLogger().debug("Found orphaned replay world {}; scheduling removal", levelId);
        mContext.setReplayLevelId(levelId);
        setCleanupState(CleanupState::ReadyToDelete);
    }

    if (mCleanupState == CleanupState::WaitingForExit) {
        mContext.joined   = false;
        mCleanupWaitTicks = 0;
        setCleanupState(CleanupState::ReadyToDelete);
    }
    if (!validReplayId(levelId)) {
        if (mCleanupWaitTicks++ == 0)
            ports::portLogger().error("Refusing to remove invalid replay world id {}", levelId);
        return;
    }

    bool const worldFilesExist = std::filesystem::exists(worldsPath / levelId, ec);
    if (ec) {
        if (mCleanupWaitTicks++ == 0) {
            ports::portLogger().error("Unable to inspect replay world {}: {}", levelId, ec.message());
        }
        return;
    }
    if (!cache.hasLevelWithId(levelId) && !worldFilesExist) {
        ports::portLogger().debug("Removed replay world {}", levelId);
        finishWorldCleanup();
        (void)tryStartPendingReload(*client);
        return;
    }

    if (mCleanupState == CleanupState::ReadyToDelete) {
        ports::portLogger().debug("Removing replay world {}", levelId);
        setCleanupState(CleanupState::DeleteIssued);
        mCleanupWaitTicks = 0;
        try {
            cache.deleteLevel(levelId);
        } catch (std::exception const& e) {
            ports::portLogger().error("Unable to remove replay world {}: {}", levelId, e.what());
        } catch (...) {
            ports::portLogger().error("Unable to remove replay world {}", levelId);
        }
        return;
    }
    if (++mCleanupWaitTicks == REPLAY_WORLD_DELETE_TIMEOUT_TICKS) {
        ports::portLogger().error("Replay world {} still exists after deletion was requested", levelId);
    }
}

bool WindowsNativeWorldLaunch::isReplayWorldCleanupPending() const noexcept {
    return mCleanupState.load(std::memory_order_acquire) != CleanupState::None;
}

void WindowsNativeWorldLaunch::setCleanupState(CleanupState state) noexcept {
    mCleanupState.store(state, std::memory_order_release);
    mContext.cleanupPending.store(state != CleanupState::None, std::memory_order_release);
}

void WindowsNativeWorldLaunch::finishWorldCleanup() {
    releaseReplayResourcePacks();
    // Leave the queued reload in place so session reset retains its restore tick.
    resetForSessionEnd();
    mContext.setReplayLevelId({});
    mCleanupWaitTicks          = 0;
    mOrphanReplayWorldsScanned = false;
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
    if (blocking) {
        mPendingReload->readySince.reset();
    } else if (!mPendingReload->readySince) {
        mPendingReload->readySince = now;
    }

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
        .elapsedMs =
            mPendingReload->readySince ? duration_cast<milliseconds>(now - *mPendingReload->readySince).count() : 0,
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
