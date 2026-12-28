#pragma once

#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayReloadState.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/core/replay/WorldDriverTypes.h"
#include "playback/game/PlatformHost.h"
#include "playback/game/System.h"
#include "playback/game/caps/WorldTypes.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::replay {

// The game thread owns transitions. Only the atomic flag/status queries may run on other threads.
class WorldSync final {
public:
    using Clock     = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    enum class Phase : std::uint8_t { Idle, Launching, Active, Leaving, CleaningUp, Failed };
    enum class DimensionEnsureOutcome : std::uint8_t { Ready, Pending, Failed };
    enum class DimensionPollOutcome : std::uint8_t { Idle, Pending, Completed, Failed };

    struct TickOutcome {
        bool                 justEnteredReplayWorld{};
        bool                 launchFailed{};
        std::string          failureReason;
        bool                 justFinishedCleanup{};
        DimensionPollOutcome dimension{DimensionPollOutcome::Idle};
    };

    struct PendingReload {
        std::filesystem::path filePath;
        int                   restoreTick{};
    };

    explicit WorldSync(game::IPlatformHost& host);
    explicit WorldSync(game::Context& context);
    ~WorldSync();
    WorldSync(WorldSync const&)            = delete;
    WorldSync& operator=(WorldSync const&) = delete;

    bool onArchiveOpened(ReplayArchiveContext const& archive, std::string* error = nullptr);
    void setSimulationMode(game::SimulationMode mode);
    [[nodiscard]] game::SimulationMode simulationMode() const { return mSimulation; }
    [[nodiscard]] bool                 enterReplayWorld(ReplayWorldSpec const& spec, std::string* error = nullptr);
    void                               leaveReplayWorld();
    TickOutcome                        tickWorldLifecycle(float dtSeconds);
    void                               sweepOrphanWorldsIfIdle();
    void                               onSessionFailure(std::string_view reason);
    void                               reset();

    [[nodiscard]] Phase                       phase() const noexcept;
    [[nodiscard]] ReplayWorldState            worldState() const;
    [[nodiscard]] bool                        hasJoinedReplayWorld() const noexcept;
    [[nodiscard]] game::WorldGuard            activeGuard() const;
    [[nodiscard]] std::optional<std::int32_t> currentDimensionId() const;

    [[nodiscard]] bool reloadReplayResourcePacks(std::filesystem::path const& replayFile, std::string* error = nullptr);
    [[nodiscard]] ServerResourcePackStatus serverResourcePackStatus() const noexcept;

    [[nodiscard]] bool hasPendingReload() const noexcept;
    [[nodiscard]] bool
    schedulePendingReload(std::filesystem::path const& filePath, int restoreTick, std::string* error = nullptr);
    // WorldSync handles named screens. Hosts supplying menu gates handle any remaining PopToStartMenu action.
    [[nodiscard]] std::optional<PendingReload>
    takePendingReload(std::optional<PendingReloadInputs> menu = std::nullopt, PendingReloadAction* action = nullptr);

    [[nodiscard]] DimensionEnsureOutcome ensureDimension(
        std::int32_t                  targetDimensionId,
        std::optional<LivePoseSample> pose                    = std::nullopt,
        TimePoint                     now                     = Clock::now(),
        bool                          relocateWithinDimension = false,
        std::function<bool()>         beforeDispatch          = {}
    );
    DimensionPollOutcome pollDimensionTransition(TimePoint now = Clock::now());
    void                 resetDimensionTracking();
    [[nodiscard]] bool   isDimensionTransitionPending() const noexcept;
    [[nodiscard]] bool   dimensionTransitionFailed() const noexcept;
    void                 setNowForTest(std::optional<TimePoint> now) noexcept;

private:
    void                    setPhase(Phase next);
    void                    publishReplayIsolation();
    void                    report(game::Status const& status) const;
    [[nodiscard]] bool      matchesLaunch(game::SessionState const& session) const;
    [[nodiscard]] bool      matchesActive(game::SessionState const& session) const;
    [[nodiscard]] bool      dispatchLaunch(std::string* error);
    [[nodiscard]] game::Status requestLeaveReplayWorld(game::WorldGuard guard);
    ReturnToStartAction     tickReturnToStart(game::SessionState const& session, TimePoint now);
    void                    popToStartMenu(game::SessionState const& session, TimePoint now);
    void                    failLaunch(std::string reason, TickOutcome& outcome);
    void                    startCleanup(game::SessionState const& session);
    void                    finishCleanup(bool deferred, TickOutcome& outcome);
    void                    requestOrphanSweep();
    void                    releasePacks();
    bool                    clearLaunchConfig(bool required = false);
    void                    cancelPendingLaunch();
    void                    cancelTransition(bool superseded);
    void                    failTransition(std::string_view reason);
    void                    clearDispatch();
    [[nodiscard]] TimePoint now() const;

    game::IPlatformHost&              mHost;
    game::SimulationMode              mSimulation{};
    protocol::WorldConfigurationStore mConfig;
    int32_t                           mTargetDimension{};
    int32_t                           mTargetSpawnY{};
    bool                              mPersistent{}, mAwaitLaunch{}, mBootstrap{};
    bool                              mShutdownRequested{};
    std::filesystem::path             mMountDir, mPackRoot;
    std::atomic<Phase>                mPhase{Phase::Idle};
    bool                              mLeavingExisting{};
    bool                              mSessionFailed{};
    bool                              mLaunchConfigRequired{};
    std::string                       mCancelledLevelId;
    bool                              mOrphanSweepDone{};
    int                               mOrphanSweepAttempts{};
    std::optional<TimePoint>          mOrphanSweepRetryAt;
    bool                              mDeleteDispatched{};
    float                             mElapsed{};
    float                             mSettled{};
    game::WorldGuard                  mPreviousGuard{};
    game::WorldGuard                  mJoinedGuard{};
    game::LaunchWorldRequest          mLaunch;
    std::string                       mDeleteId;
    std::filesystem::path             mWorldsRoot;

    std::filesystem::path                 mArchivePath;
    bool                                  mArchiveHasPacks{};
    std::string                           mResourcePacksInfo;
    std::string                           mResourcePackStack;
    std::vector<game::ResourcePackEntry>  mDeclaredPacks;
    bool                                  mPacksInUse{};
    std::atomic<ServerResourcePackStatus> mPackStatus{};

    std::optional<PendingReload> mReload;
    std::optional<TimePoint>     mCleanupFinishedAt;
    std::optional<TimePoint>     mLastPopAt;
    std::optional<TimePoint>     mReturnToStartStartedAt{};
    bool                         mPopAttemptedThisTick{};

    ReplayDimensionTransitionTracker mTracker;
    std::atomic<bool>                mDimensionFailed{};
    game::WorldGuard                 mDispatchGuard{};
    std::optional<TimePoint>         mLastAckAttempt;
    std::optional<TimePoint>         mNowForTest;
};

} // namespace playback::core::replay
