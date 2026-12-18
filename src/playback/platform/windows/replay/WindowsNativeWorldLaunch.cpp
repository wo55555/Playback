#include "playback/platform/windows/replay/WindowsNativeWorldLaunch.h"

#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/screen/MainMenuHooks.h"
#include "playback/platform/windows/visuals/ReplayAttachableHooks.h"
#include "playback/platform/windows/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/platform/windows/visuals/ReplaySubjectHideHooks.h"
#include "playback/ports/PortLogger.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/platform/windows/visuals/ReplayHudHooks.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/gui/screens/models/MinecraftScreenModel.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/DaylightCycle.h"
#include "mc/world/level/GeneratorType.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/LevelSettings.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/GameRules.h"
#include "mc/world/level/storage/LevelData.h"

#include "uuid.h"

#include <exception>
#include <random>
#include <utility>

namespace playback::platform::windows::replay {

WindowsNativeWorldLaunch::WindowsNativeWorldLaunch(WindowsReplayContext& context) : mContext(context) {}

void WindowsNativeWorldLaunch::setOnRestoreSeekRequested(std::function<void(uint64_t)> callback) {
    mOnRestoreSeekRequested = std::move(callback);
}

bool WindowsNativeWorldLaunch::isWorldLaunchReady() const noexcept {
    // This gate is for starting a world. A joined replay can queue a reload without a menu model.
    if (!screen::isMainMenuHooksReady() || !game::clientInstance()) return false;
    std::scoped_lock lock(mContext.stateMutex);
    return !mContext.screenModel.expired();
}

bool WindowsNativeWorldLaunch::enterReplayWorld(core::replay::ReplayWorldSpec const& spec, std::string* error) {
    auto reject = [error](std::string_view message) {
        if (error) *error = message;
        ports::logError("{}", message);
        return false;
    };

    if (mContext.sessionActive || mCleanupState != CleanupState::None || !mContext.replayLevelId().empty()) {
        return reject("Unable to start replay while another replay world is active or being removed");
    }
    auto client = game::clientInstance();
    if (!client || game::clientLevel() || client->hasLevel() || client->isWorldActive() || !client->isLeaveGameDone()) {
        return reject("Replay can only be started from the main menu");
    }
    auto& minecraft = client->getMinecraftGame_DEPRECATED();
    if (minecraft.isInServer() || minecraft.getServerInstance()) {
        return reject("Replay cannot start until the current world server has completely stopped");
    }

    std::shared_ptr<MinecraftScreenModel> screenModel;
    {
        std::scoped_lock lock(mContext.stateMutex);
        screenModel = mContext.screenModel.lock();
    }
    if (!screen::isMainMenuHooksReady() || !screenModel) {
        return reject("Unable to start replay because the main menu is not ready");
    }

    try {
        // Session hooks are installed on demand, after the menu readiness check.
        if (!visuals::hookReplaySubjectHide(true, visuals::SubjectHideReason::Session)
            || !visuals::isSubjectHideHooksInstalled()) {
            return reject("Unable to install replay subject hide hooks");
        }
        visuals::hookReplayAttachables(true, visuals::SubjectHideReason::Session);
        visuals::hookReplayFirstPersonHands(true, visuals::SubjectHideReason::Session);
        visuals::installReplayHudHooks();

        LevelSettings settings;
        settings.mGameType                  = GameType::Spectator;
        settings.mForceGameType             = true;
        settings.mGenerator                 = spec.useVoidGenerator ? GeneratorType::Void : GeneratorType::Flat;
        settings.mImmutableWorld            = true;
        settings.mMultiplayerGameIntent     = false;
        settings.mLANBroadcastIntent        = false;
        settings.mDisablePlayerInteractions = true;
        settings.mDefaultSpawn              = BlockPos(spec.spawnX, spec.spawnY, spec.spawnZ);
        settings.mDaylightCycle             = DaylightCycle::LockTime;
        game::compat::lockReplayWorldGameRules(*settings.mGameRules);
        {
            std::scoped_lock lock(mRecordedBlockRegistryMutex);
            if (mReplayStartGame) settings.mSeed = mReplayStartGame->mSettings->mSeed;
        }

        thread_local std::mt19937 generator(std::random_device{}());
        auto const                levelId = "pb_replay_" + uuids::to_string(uuids::uuid_random_generator(generator)());
        {
            // prepareCustomDimensions runs before launch. Publish its registrations and the ID together.
            std::scoped_lock lock(mContext.stateMutex);
            auto const       prepared = mContext.dimensionProfile.load(std::memory_order_acquire);
            auto             profile  = prepared ? std::make_shared<ReplayDimensionProfile>(*prepared)
                                                 : std::make_shared<ReplayDimensionProfile>();
            profile->replayLevelId    = levelId;
            mContext.dimensionProfile.store(std::move(profile), std::memory_order_release);
        }
        setCleanupState(CleanupState::None);
        mReplayFailed                 = false;
        mContext.worldReady           = false;
        mContext.joined               = false;
        mContext.isolatingReplayWorld = true;
        mContext.sessionActive.store(true, std::memory_order_release);

        std::string const levelName = spec.levelName.empty() ? "Playback Replay" : spec.levelName;
        screenModel->startLocalServerAsync(levelId, levelName, settings);
        // Only onLevelJoined can confirm that the requested level was actually entered.
        ports::logDebug("Submitted replay world launch for {}", levelId);
        return true;
    } catch (std::exception const& e) {
        leaveReplayWorld();
        mReplayFailed = true;
        return reject(e.what());
    }
}

void WindowsNativeWorldLaunch::leaveReplayWorld() {
    if (mCleanupState != CleanupState::None) return;
    auto const levelId = mContext.replayLevelId();
    if (levelId.empty()) {
        finishWorldCleanup();
        return;
    }

    auto const level          = game::clientLevel();
    bool const unrelatedWorld = level && !mContext.isReplayWorldLevelId(level->getLevelId());
    setCleanupState(unrelatedWorld ? CleanupState::ReadyToDelete : CleanupState::WaitingForExit);
    resetForSessionEnd();
    if (unrelatedWorld) {
        ports::logError("Cancelling replay without leaving the non-replay world {}", level->getLevelId());
        return;
    }

    auto client = game::clientInstance();
    if (!client) {
        ports::logError("Unable to leave replay world {} because the client is unavailable", levelId);
        return;
    }
    ports::logDebug("Leaving replay world {}", levelId);
    try {
        client->requestLeaveGameAsync();
    } catch (std::exception const& e) {
        deferWorldCleanup(e.what());
    } catch (...) {
        deferWorldCleanup("leave request failed");
    }
}

ports::NativeWorldLaunchState WindowsNativeWorldLaunch::observeWorldLaunchState() const noexcept {
    std::scoped_lock lock(mContext.stateMutex);
    return {
        .joined =
            mContext.sessionActive.load(std::memory_order_acquire) && mContext.joined.load(std::memory_order_acquire),
        .networkReady   = mContext.networkHandler != nullptr,
        .failed         = mReplayFailed.load(std::memory_order_acquire),
        .cleanupPending = mContext.cleanupPending.load(std::memory_order_acquire),
    };
}

void WindowsNativeWorldLaunch::cancelPendingWorldLaunch() {
    if (mContext.sessionActive && !mContext.joined) leaveReplayWorld();
}

void WindowsNativeWorldLaunch::onLevelStartJoin() {
    setMinecraftScreenModel(nullptr);
    if (mContext.sessionActive && mContext.joined) {
        leaveReplayWorld();
        mReplayFailed = true;
        return;
    }
    if (!mContext.sessionActive && mPendingReload) {
        ports::logInfo("Cancelling pending replay reload because another world join started");
        clearPendingReloadState();
    }
    mContext.clearNetworkContext();
}

void WindowsNativeWorldLaunch::onLevelJoinCancelled() {
    if (mContext.joined || mContext.replayLevelId().empty()) return;
    auto const state = mCleanupState.load(std::memory_order_acquire);
    if (state != CleanupState::WaitingForExit && (state != CleanupState::None || !mContext.sessionActive)) return;

    setCleanupState(CleanupState::ReadyToDelete);
    resetForSessionEnd();
    if (state == CleanupState::None) mReplayFailed = true;
}

void WindowsNativeWorldLaunch::onLevelJoined(Player& player) {
    if (!mContext.sessionActive || mCleanupState != CleanupState::None) return;
    auto& level = player.getLevel();
    if (!mContext.matchesReplayLevel(level)) {
        ports::logError(
            "The replay world did not open; replay cancelled (joinedLevelId={}, expectedLevelId={})",
            level.getLevelId(),
            mContext.replayLevelId()
        );
        onLevelJoinCancelled();
        return;
    }

    mContext.allowServerSubTicks(4);
    auto const* dimension = &player.getDimension();
    {
        std::scoped_lock lock(mContext.stateMutex);
        mContext.replayPlayer = &player;
        mContext.replayDimension.store(dimension, std::memory_order_release);
        mContext.joined.store(true, std::memory_order_release);
    }
    game::compat::lockReplayWorldGameRules(level.getGameRules());
    level.getLevelData().setDaylightCycle(DaylightCycle::LockTime);
    visuals::setReplayWorldEnvActive(true);

    auto const profile = mContext.dimensionProfile.load(std::memory_order_acquire);
    if (!mReplayDimensionDataPayloads.empty() || (profile && !profile->customDimensions.empty())) {
        applyRecordedDimensionDataToClient();
    }
    mContext.worldReady.store(true, std::memory_order_release);

    auto const restoreTick = std::exchange(mPendingRestoreTickAfterReload, std::nullopt);
    if (restoreTick && mOnRestoreSeekRequested) mOnRestoreSeekRequested(static_cast<uint64_t>(*restoreTick));
}

void WindowsNativeWorldLaunch::onLevelExit() {
    if (mContext.replayLevelId().empty()) return;
    auto const state = mCleanupState.load(std::memory_order_acquire);
    if (state == CleanupState::None) {
        if (!mContext.sessionActive || !mContext.joined) return;
    } else if (state != CleanupState::WaitingForExit) {
        return;
    }

    setCleanupState(CleanupState::ReadyToDelete);
    resetForSessionEnd();
    if (state == CleanupState::None) mReplayFailed = true;
}

void WindowsNativeWorldLaunch::setMinecraftScreenModel(std::shared_ptr<MinecraftScreenModel> const& model) {
    std::scoped_lock lock(mContext.stateMutex);
    mContext.screenModel = model;
}

void WindowsNativeWorldLaunch::resetForSessionEnd() {
    // Cleanup still needs the level identity, and an in-place reload needs the menu model and restore tick.
    mContext.sessionActive         = false;
    mContext.isolatingReplayWorld  = false;
    mContext.worldReady            = false;
    mContext.joined                = false;
    mContext.allowedServerSubTicks = 0;
    {
        std::scoped_lock lock(mContext.stateMutex);
        mContext.replayPlayer    = nullptr;
        mContext.replayDimension = nullptr;
        mContext.networkHandler  = nullptr;
    }
    if (!mPendingReload) mPendingRestoreTickAfterReload.reset();
    mReplayDimensionDataPayloads.clear();
    {
        std::scoped_lock lock(mRecordedBlockRegistryMutex);
        mReplayStartGame.reset();
        mRecordedBlockRegistryApplied = false;
    }
    {
        std::scoped_lock lock(mReplayItemRegistryMutex);
        mReplayItemRegistryPayload.clear();
        mRecordedItemRegistryApplied = false;
    }
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();
}

} // namespace playback::platform::windows::replay
