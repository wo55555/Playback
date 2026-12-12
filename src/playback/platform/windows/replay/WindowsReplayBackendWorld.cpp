#include "playback/platform/windows/replay/WindowsReplayBackendInternal.h"
#include "playback/platform/windows/replay/WindowsReplayWorldEnv.h"

#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplayReloadState.h"
#include "playback/game/Services.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/game/compat/SdkCompat.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/visuals/ReplayAttachableHooks.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/visuals/ReplayHudHooks.h"
#include "playback/visuals/ReplaySubjectHideHooks.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include "ll/api/thread/ServerThreadExecutor.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/gui/SceneType.h"
#include "mc/client/gui/screens/interfaces/ISceneStack.h"
#include "mc/client/gui/screens/models/MinecraftScreenModel.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/entity/components/LocalPlayerDimensionWaitComponent.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/PacketSender.h"
#include "mc/network/packet/DimensionDataPacket.h"
#include "mc/network/packet/PlayerActionPacket.h"
#include "mc/network/packet/PlayerActionType.h"
#include "mc/network/packet/RemoveActorPacket.h"
#include "mc/network/packet/RemoveObjectivePacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/server/NetworkChunkPublisher.h"
#include "mc/world/level/DaylightCycle.h"
#include "mc/world/level/DimensionManager.h"
#include "mc/world/level/GeneratorType.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/LevelSettings.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/dimension/DimensionArguments.h"
#include "mc/world/level/dimension/DimensionDefinitionGroup.h"
#if __has_include("mc/world/level/dimension/DimensionIdType.h")
#include "mc/world/level/dimension/DimensionIdType.h"
#elif __has_include("mc/common/DimensionIdType.h")
#include "mc/common/DimensionIdType.h"
#endif
#include "mc/world/level/storage/GameRule.h"
#include "mc/world/level/storage/GameRuleId.h"
#include "mc/world/level/storage/GameRules.h"
#include "mc/world/level/storage/ILevelListCache.h"
#include "mc/world/level/storage/LevelData.h"

#include "uuid.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::platform::windows::replay {

namespace detail {

void lockReplayWorldRules(GameRules& gameRules) { game::compat::lockReplayWorldGameRules(gameRules); }

} // namespace detail

namespace {

[[nodiscard]] bool isValidReplayLevelId(std::string_view levelId) {
    if (!levelId.starts_with(detail::kReplayLevelIdPrefix)) return false;

    auto uuidText = levelId.substr(detail::kReplayLevelIdPrefix.size());
    auto uuid     = uuids::uuid::from_string(uuidText);
    return uuid && uuids::to_string(*uuid) == uuidText;
}

[[nodiscard]] std::string createReplayLevelId() {
    static std::random_device randomDevice;
    static std::mt19937       generator(randomDevice());

    auto id = uuids::uuid_random_generator(generator)();
    return std::string(detail::kReplayLevelIdPrefix) + uuids::to_string(id);
}

struct DimensionIdTypeHash {
    size_t operator()(DimensionIdType const& id) const noexcept {
        return static_cast<size_t>(game::compat::dimensionIdValue(id));
    }
};

struct DimensionBidirectionalMapLayout {
    std::unordered_map<std::string, DimensionIdType>                      mRight;
    std::unordered_map<DimensionIdType, std::string, DimensionIdTypeHash> mLeft;

    [[nodiscard]] bool contains(std::string const& name) const { return mRight.contains(name); }
    [[nodiscard]] bool contains(DimensionIdType const& id) const { return mLeft.contains(id); }

    void emplace(std::string const& name, DimensionIdType const& id) {
        mRight.emplace(name, id);
        mLeft.emplace(id, name);
    }
};

struct DimensionNameIdStoreLayout {
    DimensionIdType                 mFirstCustomId;
    DimensionIdType                 mMaxId;
    DimensionIdType                 mNextCustomId;
    DimensionBidirectionalMapLayout mNameIdMap;
    DimensionBidirectionalMapLayout mUnclaimedNameIdMap;
};

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif
static_assert(offsetof(DimensionNameIdStoreLayout, mFirstCustomId) == 0);
static_assert(offsetof(DimensionNameIdStoreLayout, mMaxId) == 2);
static_assert(offsetof(DimensionNameIdStoreLayout, mNextCustomId) == 4);
static_assert(offsetof(DimensionNameIdStoreLayout, mNameIdMap) == 8);
static_assert(offsetof(DimensionNameIdStoreLayout, mUnclaimedNameIdMap) == 136);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
static_assert(sizeof(DimensionNameIdStoreLayout) == 264);

template <typename Store>
[[nodiscard]] auto* resolveDimensionNameIdStore(Store* rawStore) noexcept {
    if constexpr (requires {
                      rawStore->mNameIdMap.mRight;
                      rawStore->mNameIdMap.mLeft;
                      rawStore->mNextCustomId;
                      rawStore->mMaxId;
                  }) {
        static_assert(sizeof(Store) == sizeof(DimensionNameIdStoreLayout));
        return rawStore;
    } else {
        return reinterpret_cast<DimensionNameIdStoreLayout*>(rawStore);
    }
}

template <typename Def>
[[nodiscard]] std::optional<std::pair<int32_t, int32_t>>
extractDimensionDefinitionHeightRange(Def const& def) noexcept {
    int32_t minHeight   = 0;
    int64_t maxHeight64 = 0;
    if constexpr (requires {
                      def.mMinY;
                      def.mHeightRange;
                  }) {
        if (def.mHeightRange <= 0) return std::nullopt;
        minHeight   = def.mMinY;
        maxHeight64 = static_cast<int64_t>(def.mMinY) + static_cast<int64_t>(def.mHeightRange);
    } else {
        minHeight   = def.mHeightMinimum;
        maxHeight64 = static_cast<int64_t>(def.mHeightMaximum);
    }
    if (maxHeight64 < std::numeric_limits<int32_t>::min() || maxHeight64 > std::numeric_limits<int32_t>::max()) {
        return std::nullopt;
    }
    auto const maxHeight = static_cast<int32_t>(maxHeight64);
    if (!detail::isValidRecordedHeightRange(minHeight, maxHeight)) return std::nullopt;
    return std::pair{minHeight, maxHeight};
}

template <typename Def>
void copyDimensionDefinition(Def& dst, Def const& src) {
    if constexpr (requires {
                      dst.mMinY;
                      dst.mHeightRange;
                  }) {
        dst.mMinY        = src.mMinY;
        dst.mHeightRange = src.mHeightRange;
    } else {
        dst.mHeightMinimum = src.mHeightMinimum;
        dst.mHeightMaximum = src.mHeightMaximum;
    }
    if constexpr (requires { dst.mCloudHeight; }) {
        dst.mCloudHeight = src.mCloudHeight;
    }
    if constexpr (requires { dst.mRenderClouds; }) {
        dst.mRenderClouds = src.mRenderClouds;
    }
    dst.mGeneratorType = src.mGeneratorType;
    [&](auto& target, auto const& source) {
        if constexpr (requires { target.mDimensionType; }) {
            target.mDimensionType = source.mDimensionType;
        }
    }(dst, src);
    if constexpr (requires { dst.mPackId; }) {
        dst.mPackId = src.mPackId;
    }
    if constexpr (requires { dst.mDefaultBiome; }) {
        dst.mDefaultBiome = src.mDefaultBiome;
    }
}

} // namespace

std::unique_ptr<ports::IWorldEnvironment> WindowsReplayBackend::makeWorldEnvironment(WindowsReplayBackend& backend) {
    return std::make_unique<WindowsReplayWorldEnv>(backend);
}

bool WindowsReplayBackend::isReplayLevel(Level const& level) {
    auto const* backend = dynamic_cast<WindowsReplayBackend const*>(playback::replay::tryActiveReplayHookBridge());
    if (!backend) {
        return false;
    }
    return (backend->isActive() || backend->isReplayWorldCleanupPending()) && !backend->mReplayLevelId.empty()
        && level.getLevelId() == backend->mReplayLevelId;
}

bool WindowsReplayBackend::isReplayWorldLevelId(std::string_view levelId) const {
    auto const profile = mReplayDimensionProfile.load(std::memory_order_acquire);
    return profile && levelId == profile->levelId;
}

bool WindowsReplayBackend::enterReplayWorld(core::replay::ReplayWorldSpec const& spec, std::string* error) {
    auto setError = [error](std::string_view message) {
        if (error) *error = std::string(message);
    };

    if (mActive || mCleanupState != CleanupState::None || !mReplayLevelId.empty()) {
        constexpr std::string_view kMsg =
            "Unable to start replay while another replay world is active or being removed";
        setError(kMsg);
        detail::getLogger().error("{}", kMsg);
        return false;
    }

    auto client = playback::game::clientInstance();
    if (!client || playback::game::clientLevel() || client->hasLevel() || client->isWorldActive()
        || !client->isLeaveGameDone()) {
        constexpr std::string_view kMsg = "Replay can only be started from the main menu";
        setError(kMsg);
        detail::getLogger().error("{}", kMsg);
        return false;
    }

    auto& game = client->getMinecraftGame_DEPRECATED();
    if (game.isInServer() || game.getServerInstance()) {
        constexpr std::string_view kMsg = "Replay cannot start until the current world server has completely stopped";
        setError(kMsg);
        detail::getLogger().error("{}", kMsg);
        return false;
    }

    auto screenModel = mScreenModel.lock();
    if (!screenModel) {
        constexpr std::string_view kMsg = "Unable to start replay because the main menu is not ready";
        setError(kMsg);
        detail::getLogger().error("{}", kMsg);
        return false;
    }

    detail::forceFirstPersonCamera();
    mScreenPreviewState.reset();
    mWaitingForScreenClose.store(false, std::memory_order_release);
    // Installed once per replay (inert until the subject is hidden) so toggling follow never hooks anything.
    visuals::hookReplaySubjectHide(true, visuals::SubjectHideReason::Session);
    visuals::hookReplayAttachables(true, visuals::SubjectHideReason::Session);
    visuals::hookReplayFirstPersonHands(true, visuals::SubjectHideReason::Session);
    visuals::installReplayHudHooks();

    try {
        if (!mInitialConfigPackets.empty()) {
            if (!prepareReplayResourcePacks(mInitialConfigPackets)) {
                throw std::runtime_error("Unable to prepare the recorded resource-pack configuration");
            }
            prepareRecordedBlockRegistry(mInitialConfigPackets);
            prepareRecordedItemRegistry(mInitialConfigPackets);
        }

        bool  daylightLocked          = false;
        bool  gameRuleDoDaylightCycle = true;
        bool  gameRuleDoWeatherCycle  = true;
        float rainLevel               = 0.0f;
        float lightningLevel          = 0.0f;
        if (mReplayStartGame) {
            auto const&         recordedSettings = *mReplayStartGame->mSettings;
            DaylightCycle const recordedCycle    = recordedSettings.mDaylightCycle;
            daylightLocked = recordedCycle == DaylightCycle::AlwaysDay || recordedCycle == DaylightCycle::LockTime;
            if (!daylightLocked) {
                gameRuleDoDaylightCycle = recordedSettings.mGameRules->getBool(
                    GameRuleId{static_cast<int>(GameRules::GameRulesIndex::DoDaylightCycle)},
                    true
                );
            }
            gameRuleDoWeatherCycle = recordedSettings.mGameRules->getBool(
                GameRuleId{static_cast<int>(GameRules::GameRulesIndex::DoWeatherCycle)},
                true
            );
            rainLevel      = recordedSettings.mRainLevel;
            lightningLevel = recordedSettings.mLightningLevel;
        }
        mEnvironment.state()
            .applyStartGame(daylightLocked, gameRuleDoDaylightCycle, gameRuleDoWeatherCycle, rainLevel, lightningLevel);

        LevelSettings settings;
        settings.mGameType                  = GameType::Spectator;
        settings.mForceGameType             = true;
        settings.mGenerator                 = spec.useVoidGenerator ? GeneratorType::Void : GeneratorType::Flat;
        settings.mImmutableWorld            = true;
        settings.mMultiplayerGameIntent     = false;
        settings.mLANBroadcastIntent        = false;
        settings.mDisablePlayerInteractions = true;
        if (!mSnapshotContexts.empty()) {
            auto const& context    = mSnapshotContexts.front();
            settings.mDefaultSpawn = BlockPos(Vec3{context.x, context.y, context.z});
        } else {
            settings.mDefaultSpawn = BlockPos(spec.spawnX, spec.spawnY, spec.spawnZ);
        }
        settings.mDaylightCycle = DaylightCycle::LockTime;
        detail::lockReplayWorldRules(*settings.mGameRules);
        if (mReplayStartGame) {
            settings.mSeed = mReplayStartGame->mSettings->mSeed;
        }

        mReplayLevelId            = createReplayLevelId();
        auto dimensionProfile     = std::make_shared<ReplayDimensionProfile>();
        dimensionProfile->levelId = mReplayLevelId;
        for (auto const& snapshot : mSnapshotContexts) {
            auto const minimum = snapshot.dimensionMinHeight;
            auto const maximum = snapshot.dimensionMaxHeight;
            if (!detail::isValidRecordedHeightRange(minimum, maximum)) {
                throw std::runtime_error(
                    std::format(
                        "Replay dimension {} has invalid recorded height range [{}, {})",
                        snapshot.dimensionId,
                        minimum,
                        maximum
                    )
                );
            }

            if (!snapshot.dimensionName.empty()) {
                dimensionProfile->names.insert_or_assign(snapshot.dimensionId, snapshot.dimensionName);
            }

            core::replay::RecordedDimensionHeightRange const range{minimum, maximum};
            auto const [it, inserted] = dimensionProfile->heightRanges.emplace(snapshot.dimensionId, range);
            if (!inserted && it->second != range) {
                throw std::runtime_error(
                    std::format(
                        "Replay dimension {} has conflicting recorded height ranges [{}, {}) and [{}, {})",
                        snapshot.dimensionId,
                        it->second.minimum,
                        it->second.maximum,
                        minimum,
                        maximum
                    )
                );
            }
        }

        mReplayDimensionDataPayloads.clear();
        if (!mInitialConfigPackets.empty()) {
            extractRecordedCustomDimensions(mInitialConfigPackets, *dimensionProfile, mReplayDimensionDataPayloads);
        }
        for (auto const& snapshot : mSnapshotContexts) {
            if (snapshot.dimensionId < detail::kFirstCustomDimensionId) continue;
            auto [it, inserted] = dimensionProfile->customDimensions.try_emplace(snapshot.dimensionId);
            if (!inserted) continue;

            auto& fallback       = it->second;
            fallback.dimensionId = snapshot.dimensionId;
            fallback.name        = !snapshot.dimensionName.empty() ? snapshot.dimensionName
                                                                   : std::format("playback:custom_{}", snapshot.dimensionId);
            fallback.minHeight   = snapshot.dimensionMinHeight;
            fallback.maxHeight   = snapshot.dimensionMaxHeight;
            detail::applyDimensionDefinitionFields(
                fallback.definition,
                fallback.minHeight,
                fallback.maxHeight,
                game::compat::makeDimensionType(snapshot.dimensionId),
                /*isFallback=*/true
            );
            dimensionProfile->names.insert_or_assign(snapshot.dimensionId, fallback.name);
        }
        mReplayDimensionProfile.store(std::move(dimensionProfile), std::memory_order_release);

        mCleanupState = CleanupState::None;
        mReplayFailed = false;
        mWorldReady   = false;
        mReplayWorldJoined.store(false, std::memory_order_release);
        mActive.store(true, std::memory_order_release);
        integration::ModDataRegistry::instance().beginReplaySession();
        integration::setCompatReplayClock(mCurrentTick, true);
        publishCompatSnapshot();

        std::string const levelName = spec.levelName.empty() ? std::string("Playback Replay") : spec.levelName;
        screenModel->startLocalServerAsync(mReplayLevelId, levelName, settings);
        detail::getLogger().debug("Starting replay from {} in {}", mReplayFilePath, mReplayLevelId);
        return true;
    } catch (std::exception const& e) {
        setError(e.what());
        detail::getLogger().error("Unable to start replay: {}", e.what());
        leaveReplayWorld();
        return false;
    }
}

void WindowsReplayBackend::leaveReplayWorld() {
    clearPendingReloadState();
    if (mReplayLevelId.empty()) {
        finishWorldCleanup();
        return;
    }
    if (mCleanupState != CleanupState::None) return;

    if (auto level = playback::game::clientLevel(); level && !isReplayLevel(level.value())) {
        detail::getLogger().error("Cancelling replay without leaving the non-replay world {}", level->getLevelId());
        mCleanupState     = CleanupState::ReadyToDelete;
        mCleanupWaitTicks = 0;
        clearReplayData();
        visuals::setReplayWorldEnvActive(false);
        visuals::clearEntityVisibility();
        mReplayWorldJoined = false;
        return;
    }

    mCleanupState     = CleanupState::WaitingForExit;
    mCleanupWaitTicks = 0;
    clearReplayData();
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();

    auto client = playback::game::clientInstance();
    if (!client) {
        detail::getLogger().error("Unable to leave replay world {} because the client is unavailable", mReplayLevelId);
        return;
    }

    detail::getLogger().debug("Leaving replay world {}", mReplayLevelId);
    client->requestLeaveGameAsync();
}

ports::ReplayWorldState WindowsReplayBackend::worldState() const {
    ports::ReplayWorldState state{};
    state.active                     = mActive.load(std::memory_order_acquire);
    state.joined                     = mReplayWorldJoined.load(std::memory_order_acquire);
    state.ready                      = mWorldReady;
    state.dimensionTransitionPending = mDimensionTransition.isPending();
    state.transitioning         = state.active && (!state.joined || !state.ready || state.dimensionTransitionPending);
    state.networkReady          = mNetworkHandler != nullptr;
    state.failed                = mReplayFailed;
    state.readerBoundaryPending = mChunkInjectionPending || mDimensionTransition.pendingSnapshotApply().has_value();
    return state;
}

void WindowsReplayBackend::schedulePendingReload(std::filesystem::path const& filePath, int restoreTick) {
    if (filePath.empty()) {
        return;
    }
    mPendingReload                 = PendingReloadState{filePath};
    mPendingRestoreTickAfterReload = std::max(0, restoreTick);
    detail::getLogger().debug(
        "Scheduled in-place reload of replay {} (restoreTick={})",
        mPendingReload->replayPath,
        *mPendingRestoreTickAfterReload
    );
}

void WindowsReplayBackend::enforceReplayWorldTime(std::optional<float> partialTickOverride) {
    core::replay::EnvironmentSample sample;
    sample.sessionActive = mActive.load(std::memory_order_acquire);
    sample.hasPlayer     = mReplayPlayer != nullptr;
    if (mReplayPlayer) {
        auto& dimension   = mReplayPlayer->getDimension();
        sample.hasWeather = dimension.mHasWeather && dimension.mWeather.get() != nullptr;
    }
    sample.paused                     = mIsPaused;
    sample.seekTargetTick             = mSeekTargetTick;
    sample.partialTickOverridePresent = partialTickOverride.has_value();
    if (partialTickOverride) {
        sample.partialTickOverride = *partialTickOverride;
    } else if (mEnvironment.state().recordedTime() && mEngine) {
        if (auto const entitySample = mEngine->getEntityRenderSampleTime()) {
            sample.entityPartialTick = entitySample->partialTick();
        }
    }
    mEnvironment.enforce(sample);
}

ports::SnapshotPrepareResult
WindowsReplayBackend::prepareSnapshot(int32_t /*chunkIndex*/, core::format::PlaybackSnapshotContext const& ctx) {
    if (mReplayFailed) {
        return ports::SnapshotPrepareResult::Failed;
    }
    if (!refreshReplayPlayer()) {
        return mDimensionTransition.isPending() ? ports::SnapshotPrepareResult::Deferred
                                                : ports::SnapshotPrepareResult::Failed;
    }

    auto const targetDimension = game::compat::makeDimensionType(ctx.dimensionId);
    if (!ensureReplayDimension(targetDimension, ctx, false)) {
        return mReplayFailed ? ports::SnapshotPrepareResult::Failed : ports::SnapshotPrepareResult::Deferred;
    }

    mActiveSnapshotContext = ctx;
    return ports::SnapshotPrepareResult::Ready;
}

void WindowsReplayBackend::primePausedWeatherRenderer() {
    if (!mActive || !mWorldReady || pendingReplayDimension()) return;
    bool const needsPrecipitation = mEnvironment.state().needsPrecipitation();
    if (!needsPrecipitation) {
        mWeatherRendererNeedsPrime = false;
        mLastPrimedWeatherPos.reset();
        return;
    }
    auto client = playback::game::clientInstance();
    if (!client) return;
    auto* renderer = client->getLevelRenderer();
    if (!renderer) return;
    auto* playerRenderer = renderer->mLevelRendererPlayer.get();
    if (!playerRenderer) return;
    auto const& rawCamPos = playerRenderer->mWorldSpaceCamera->mPosition.get();
    Vec3 const  camPos{rawCamPos.x, rawCamPos.y, rawCamPos.z};
    bool const  forcePrime = mWeatherRendererNeedsPrime || !mLastPrimedWeatherPos;
    bool const  movedFar   = mIsPaused && mLastPrimedWeatherPos && camPos.distanceToSqr(*mLastPrimedWeatherPos) > 64.0f;
    if (!forcePrime && !movedFar) return;
    playerRenderer->tickRain();
    if (forcePrime) playerRenderer->tickRain();
    mWeatherRendererNeedsPrime = false;
    mLastPrimedWeatherPos      = camPos;
}

bool WindowsReplayBackend::ensureReplayDimension(
    DimensionType                                target,
    core::format::PlaybackSnapshotContext const& ctx,
    bool                                         relocateWithinDimension
) {
    if (!mReplayPlayer) return false;
    if (auto const pending = pendingReplayDimension()) {
        if (*pending == target) return false;
        detail::getLogger().info(
            "Superseding pending replay dimension transition to {} with new target {}",
            game::compat::dimensionIdValue(*pending),
            game::compat::dimensionIdValue(target)
        );
        mDimensionTransition.supersede();
    }
    bool const changesDimension = mReplayPlayer->getDimensionId() != target;
    if (!changesDimension && !relocateWithinDimension) {
        mReplayDimension.store(&mReplayPlayer->getDimension(), std::memory_order_release);
        return true;
    }
    if (changesDimension && mExportTimelineActive && mEngine) {
        mEngine->setExportCameraViewpoint(std::nullopt);
    }

    auto       playerUuid        = mReplayPlayer->getUuid();
    auto       replayLevelId     = mReplayLevelId;
    auto       sourceDimension   = mReplayPlayer->getDimensionId();
    auto       position          = Vec3{ctx.x, ctx.y - detail::kServerEyeHeight, ctx.z};
    auto       rotation          = Vec2{ctx.pitch, ctx.yaw};
    auto       request           = mDimensionTransition.prepareTransition();
    auto const generation        = request->generation;
    auto*      generationCounter = &mDimensionTransition.generationCounter();
    mObserverServerSyncEpoch.fetch_add(1, std::memory_order_acq_rel);
    mObserverServerPositionDirty = false;
    mLastObserverServerSyncChunk.reset();
    mObserverPreviewInRange = false;

    if (!clearRecordedEntities()) {
        detail::getLogger().error(
            "Unable to clear recorded entities before leaving replay dimension {}",
            game::compat::dimensionIdValue(sourceDimension)
        );
        mReplayFailed = true;
        return false;
    }

    // Stop applying source-dimension protection before destination packets can arrive.
    mSnapshotChunks.clear();
    mApplyingSnapshotChunks.clear();
    mChunkIsolationDimension.reset();
    mReplayDimension.store(nullptr, std::memory_order_release);
    mDimensionTransition
        .activate(request, game::compat::dimensionIdValue(target), {}, std::chrono::steady_clock::now());

    detail::getLogger().debug(
        "Replay dimension transition generation {} started at tick {} from dimension {} to {}",
        generation,
        mCurrentTick,
        game::compat::dimensionIdValue(sourceDimension),
        game::compat::dimensionIdValue(target)
    );
    auto const targetId = game::compat::dimensionIdValue(target);
    auto const profile  = mReplayDimensionProfile.load(std::memory_order_acquire);
    if (targetId >= detail::kFirstCustomDimensionId) {
        applyRecordedDimensionDataToClient();
    }

    std::string targetName;
    if (profile) {
        if (auto const it = profile->customDimensions.find(targetId); it != profile->customDimensions.end()) {
            targetName = it->second.name;
        } else if (auto const nameIt = profile->names.find(targetId); nameIt != profile->names.end()) {
            targetName = nameIt->second;
        }
    }

    ll::thread::ServerThreadExecutor::getDefault().execute([request,
                                                            generation,
                                                            generationCounter,
                                                            playerUuid,
                                                            replayLevelId = std::move(replayLevelId),
                                                            position,
                                                            rotation,
                                                            target,
                                                            profile,
                                                            targetName = std::move(targetName)] {
        if (generationCounter->load(std::memory_order_acquire) != generation) return;
        auto expected = core::replay::DimensionTransitionStatus::Pending;
        if (!request->status.compare_exchange_strong(
                expected,
                core::replay::DimensionTransitionStatus::Dispatching,
                std::memory_order_acq_rel,
                std::memory_order_acquire
            )) {
            return;
        }

        auto fail = [&request] {
            auto expectedStatus = core::replay::DimensionTransitionStatus::Dispatching;
            request->status.compare_exchange_strong(
                expectedStatus,
                core::replay::DimensionTransitionStatus::Failed,
                std::memory_order_acq_rel,
                std::memory_order_acquire
            );
        };

        try {
            if (generationCounter->load(std::memory_order_acquire) != generation) return;
            auto level = playback::game::serverLevel();
            if (!level || level->getLevelId() != replayLevelId) {
                detail::getLogger().error("Unable to change replay dimension: replay server level is unavailable");
                fail();
                return;
            }

            auto const targetIdVal = game::compat::dimensionIdValue(target);
            if (targetIdVal >= detail::kFirstCustomDimensionId && profile) {
                if (auto const it = profile->customDimensions.find(targetIdVal);
                    it != profile->customDimensions.end()) {
                    registerCustomDimension(*level, it->second, "server");
                }
            }

            auto targetDimension = level->getOrCreateDimension(target).lock();
            // Custom dimension ids are absent from VanillaDimensions, so resolve them by name instead.
            if (!targetDimension && !targetName.empty()) {
                targetDimension = level->getDimensionManager().getOrCreateDimension(targetName).lock();
            }
            auto* player = level->getPlayer(playerUuid);
            if (!targetDimension || !player) {
                detail::getLogger().error(
                    "Unable to change replay dimension to {}: target dimension or server player is unavailable",
                    targetIdVal
                );
                fail();
                return;
            }

            if (generationCounter->load(std::memory_order_acquire) != generation) {
                fail();
                return;
            }

            // Revisited dimensions need a fresh native LevelChunk publication.
            auto const& chunkPublisher = player->mChunkPublisherView.get();
            if (chunkPublisher) chunkPublisher->clearRegion();
            auto const teleportDimension = targetDimension->getDimensionId();
            player->teleport(position, teleportDimension, rotation);
            if (generationCounter->load(std::memory_order_acquire) != generation) {
                fail();
                return;
            }
            auto expectedStatus = core::replay::DimensionTransitionStatus::Dispatching;
            if (!request->status.compare_exchange_strong(
                    expectedStatus,
                    core::replay::DimensionTransitionStatus::Succeeded,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire
                )) {
                return;
            }
        } catch (std::exception const& e) {
            detail::getLogger()
                .error("Unable to change replay dimension to {}: {}", game::compat::dimensionIdValue(target), e.what());
            fail();
        } catch (...) {
            detail::getLogger().error(
                "Unable to change replay dimension to {}",
                game::compat::dimensionIdValue(target)
            );
            fail();
        }
    });
    return false;
}

void WindowsReplayBackend::processPendingDimensionTransition() {
    auto const pending = pendingReplayDimension();
    if (!pending) return;
    auto const request = mDimensionTransition.request();
    if (!request) {
        mReplayFailed = true;
        throw std::runtime_error("Replay dimension transition lost its server request");
    }

    auto const status = request->status.load(std::memory_order_acquire);
    if (status == core::replay::DimensionTransitionStatus::Failed
        || status == core::replay::DimensionTransitionStatus::Cancelled) {
        mReplayFailed = true;
        throw std::runtime_error("Replay server dimension transition failed");
    }

    auto const now              = std::chrono::steady_clock::now();
    auto const elapsed          = now - mDimensionTransition.startedAt();
    bool const playerAvailable  = refreshReplayPlayer();
    bool const dimensionMatches = playerAvailable && mReplayPlayer->getDimensionId() == *pending;
    auto const waitComponent =
        playerAvailable ? mReplayPlayer->getEntityContext().tryGetComponent<LocalPlayerDimensionWaitComponent>()
                        : nullptr;
    bool const waitingForAcknowledgment =
        waitComponent && waitComponent->mWaitingForServerDimensionChangeAcknowledgment;
    auto const client               = playback::game::clientInstance();
    bool const loadingScreenVisible = client
                                   && (client->isShowingLoadingScreen() || client->isShowingProgressScreen()
                                       || client->isShowingWorldProgressScreen());
    bool const readyToRender = client && client->isReadyToRender();

    if (elapsed >= DIMENSION_TRANSITION_TIMEOUT) {
        detail::getLogger().error(
            "Replay dimension transition generation {} to {} timed out after {} ms with request status {}; "
            "playerAvailable={}, currentDimension={}, dimensionMatches={}, waitingForAck={}, loadingScreen={}, "
            "readyToRender={}",
            request->generation,
            game::compat::dimensionIdValue(*pending),
            mDimensionTransition.elapsedMs(now),
            static_cast<int>(status),
            playerAvailable,
            playerAvailable ? game::compat::dimensionIdValue(mReplayPlayer->getDimensionId()) : 0,
            dimensionMatches,
            waitingForAcknowledgment,
            loadingScreenVisible,
            readyToRender
        );
        mReplayFailed = true;
        throw std::runtime_error("Replay dimension transition timed out");
    }

    if (!playerAvailable) {
        mDimensionTransition.setSettledUpdates(0);
        return;
    }

    if (status == core::replay::DimensionTransitionStatus::Succeeded && dimensionMatches && waitingForAcknowledgment
        && elapsed >= DIMENSION_ACK_FALLBACK_DELAY) {
        if (client) {
            bool expected = false;
            if (request->acknowledgmentFallbackQueued
                    .compare_exchange_strong(expected, true, std::memory_order_acq_rel, std::memory_order_acquire)) {
                PlayerActionPacket acknowledgment{};
                acknowledgment.mAction    = PlayerActionType::ChangeDimensionAck;
                acknowledgment.mRuntimeId = mReplayPlayer->getRuntimeID();
                client->getPacketSender().sendToServer(acknowledgment);
                detail::getLogger().debug(
                    "Sent replay dimension acknowledgment fallback from the client for generation {}",
                    request->generation
                );
            }
        }
    }

    bool const acknowledgmentGraceComplete =
        !waitingForAcknowledgment || request->acknowledgmentFallbackQueued.load(std::memory_order_acquire);
    if (status != core::replay::DimensionTransitionStatus::Succeeded || !dimensionMatches
        || !acknowledgmentGraceComplete) {
        mDimensionTransition.setSettledUpdates(0);
        return;
    }

    if (waitingForAcknowledgment && mDimensionTransition.settledUpdates() == 0) {
        detail::getLogger().warn(
            "Replay dimension transition generation {} reached dimension {} but its client acknowledgment remains "
            "pending; continuing after the fallback grace period",
            request->generation,
            game::compat::dimensionIdValue(*pending)
        );
    }

    if (!client) {
        mDimensionTransition.setSettledUpdates(0);
        return;
    }

    if (loadingScreenVisible && mDimensionTransition.settledUpdates() == 0) {
        detail::getLogger().debug(
            "Replay dimension transition generation {} reached dimension {} behind the loading screen "
            "(readyToRender={})",
            request->generation,
            game::compat::dimensionIdValue(*pending),
            readyToRender
        );
    }

    auto const settledUpdates = mDimensionTransition.settledUpdates() + 1;
    mDimensionTransition.setSettledUpdates(settledUpdates);
    if (settledUpdates >= DIMENSION_TRANSITION_SETTLE_UPDATES) {
        completeReplayDimensionTransition();
    }
}

void WindowsReplayBackend::completeReplayDimensionTransition() {
    if (!refreshReplayPlayer()) return;
    auto const request             = mDimensionTransition.request();
    auto const completedGeneration = request->generation;
    auto const elapsedMs           = mDimensionTransition.elapsedMs(std::chrono::steady_clock::now());
    detail::getLogger().debug(
        "Replay dimension transition generation {} completed at tick {} in dimension {} after {} ms",
        completedGeneration,
        mCurrentTick,
        game::compat::dimensionIdValue(mReplayPlayer->getDimensionId()),
        elapsedMs
    );
    mReplayDimension.store(&mReplayPlayer->getDimension(), std::memory_order_release);
    mDimensionTransition.noteCompleted(completedGeneration);
    resetDimensionScopedReplayState();
    mSeekDeferral.setDimensionEntryChunks(true);
    mChunkIsolationDimension = mReplayPlayer->getDimensionId();
    // The observer keeps its old coordinates in the new dimension; bring it to the recorded player once that is known.
    if (!mExportTimelineActive) mTeleportToSubjectPending = true;
}

void WindowsReplayBackend::resetDimensionScopedReplayState() {
    clearSeekChunkDeferral();
    mSeekBulkCatchUpDirty        = false;
    mFlushingSnapshotGamePackets = false;
    mChunkInjectionPending       = false;
    mChunkInjectionPlanPrepared  = false;
    mApplyingChunkSnapshot       = false;
    mCenterChunksReady           = false;
    mSnapshotGamePacketPhase     = SnapshotGamePacketPhase::StreamingChunks;
    mPendingLevelChunkIndices.clear();
    mPendingSubChunkIndices.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mRemainingSubChunkPacketsByColumn.clear();
    mPendingSnapshotLocalPlayer.reset();
    mSnapshotChunks.clear();
    mApplyingSnapshotChunks.clear();
    mChunkIsolationDimension.reset();
    mAppliedSnapshotColumns.clear();
    mPendingSnapshotColumns.clear();
    mDirtySnapshotColumns.clear();
    mReusableSnapshotColumns.clear();
    mDirectSnapshotColumns.clear();
    mDirectSubChunkColumns.clear();
    mDirectLevelChunkIndices.clear();
    mCenterChunkPositions.clear();
    mRecordedEntityIds.clear();
    mRecordedPlayerIds.clear();
    mReplayHandBobTick.clear();
    mReplayWalkAnimations.clear();
    if (mReplayHotbars) mReplayHotbars->clear();
    clearReplayPlayers(false);
    mRecordedLocalPlayerId.reset();
    visuals::setReplaySubject(std::nullopt);
    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mPendingLevelChunks.clear();
        mCompletedLevelChunkPositions.clear();
        mNewlyCompletedLevelChunkPositions.clear();
        mRetainedReplayChunks.clear();
    }
}

bool WindowsReplayBackend::refreshReplayPlayer() {
    auto  client = playback::game::clientInstance();
    auto* player = client ? client->getLocalPlayer() : nullptr;
    if (!player || !isReplayLevel(player->getLevel())) {
        // Stale on failure: callers must not act on a player object the engine may have already destroyed.
        mReplayPlayer = nullptr;
        return false;
    }

    mReplayPlayer = player;
    mClientThreadId.store(std::this_thread::get_id(), std::memory_order_release);
    if (auto const pending = pendingReplayDimension(); pending && player->getDimensionId() != *pending) {
        mReplayDimension.store(nullptr, std::memory_order_release);
    } else {
        mReplayDimension.store(&player->getDimension(), std::memory_order_release);
    }
    return true;
}

bool WindowsReplayBackend::clearRecordedEntities() {
    visuals::setReplaySubject(std::nullopt);
    clearReplayPlayers(false);
    mReplayHandBobTick.clear();
    mReplayWalkAnimations.clear();
    if (mReplayHotbars) mReplayHotbars->clear();
    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    mRecordedPlayerIds.clear();
    mSeekBulkCatchUpDirty = false;
    if (mRecordedEntityIds.empty()) return true;
    if (!mNetworkHandler) return false;

    auto ids = std::move(mRecordedEntityIds);
    mRecordedEntityIds.clear();
    mHeldItemUse.clear();
    for (auto const& id : ids) {
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::RemoveActor);
        if (!packet || !packet->mHandler) return false;
        static_cast<RemoveActorPacket&>(*packet).mEntityId = id;

        mInjectingPacket.store(packet.get(), std::memory_order_release);
        detail::InjectionReset reset{mInjectingPacket};
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }
    return true;
}

bool WindowsReplayBackend::clearReplayObjectives() {
    if (mReplayScoreboard.empty()) return true;
    if (!mNetworkHandler) return false;

    for (auto const& objectiveName : mReplayScoreboard.takeObjectives()) {
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::RemoveObjective);
        if (!packet || !packet->mHandler) return false;
        static_cast<RemoveObjectivePacket&>(*packet).mObjectiveName = objectiveName;

        mInjectingPacket.store(packet.get(), std::memory_order_release);
        detail::InjectionReset reset{mInjectingPacket};
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }
    return true;
}

void WindowsReplayBackend::allowServerSubTicks(int count) noexcept {
    if (count <= 0) return;
    int current = mAllowedServerSubTicks.load(std::memory_order_acquire);
    while (current < count
           && !mAllowedServerSubTicks
                   .compare_exchange_weak(current, count, std::memory_order_acq_rel, std::memory_order_acquire)) {}
}

bool WindowsReplayBackend::shouldSuppressServerSubTick(Level& level) noexcept {
    if (!isIsolatingReplayWorld() || !mReplayWorldJoined.load(std::memory_order_acquire)
        || mDimensionTransition.isPending() || isReplayWorldCleanupPending()
        || !isReplayWorldLevelId(level.getLevelId())) {
        return false;
    }

    int allowed = mAllowedServerSubTicks.load(std::memory_order_acquire);
    while (allowed > 0) {
        if (mAllowedServerSubTicks
                .compare_exchange_weak(allowed, allowed - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return false;
        }
    }
    return true;
}

void WindowsReplayBackend::configureReplayDimension(DimensionArguments& arguments) const {
    auto profile = mReplayDimensionProfile.load(std::memory_order_acquire);
    if (!profile || arguments.mDerived->mLevel.getLevelId() != profile->levelId) return;

    auto const dimensionId = game::compat::dimensionIdValue(*arguments.mDimId);
    if (auto const name = profile->names.find(dimensionId); name != profile->names.end()) {
        arguments.mName = name->second;
    }

    auto const range = profile->heightRanges.find(dimensionId);
    if (range == profile->heightRanges.end()) return;

    arguments.mHeightRange->mMin = static_cast<short>(range->second.minimum);
    arguments.mHeightRange->mMax = static_cast<short>(range->second.maximum);
}

void WindowsReplayBackend::extractRecordedCustomDimensions(
    std::vector<core::format::SerializedPacket> const&       packets,
    ReplayDimensionProfile&                                  profile,
    std::vector<core::replay::RecordedDimensionDataPayload>& outPayloads
) {
    for (auto const& packet : packets) {
        if (packet.packetId != static_cast<uint16_t>(MinecraftPacketIds::DimensionDataPacket)) continue;

        auto pkt = MinecraftPackets::createPacket(MinecraftPacketIds::DimensionDataPacket);
        if (!pkt) {
            detail::getLogger().warn("Unable to create DimensionDataPacket while inspecting recorded dimensions");
            continue;
        }
        ReadOnlyBinaryStream stream(packet.payload, false);
        if (!pkt->read(stream) || !stream.ensureReadCompleted()) {
            detail::getLogger().warn("Unable to decode recorded DimensionDataPacket");
            continue;
        }

        if (std::ranges::none_of(outPayloads, [&](auto const& entry) { return entry.payload == packet.payload; })) {
            outPayloads.push_back(core::replay::RecordedDimensionDataPayload{packet.payload, false});
        }

        auto const& dimensionPacket = static_cast<DimensionDataPacket const&>(*pkt);
        for (auto const& [name, def] : dimensionPacket.mDimensionDefinitionGroup->mDimensionDefinitions.get()) {
            [&](auto const& definition) {
                if constexpr (requires { definition.mDimensionType; }) {
                    int32_t const dimId = game::compat::dimensionIdValue(*definition.mDimensionType);
                    if (dimId < detail::kFirstCustomDimensionId || dimId >= std::numeric_limits<uint16_t>::max()
                        || name.empty()) {
                        return;
                    }

                    auto const packetRange = extractDimensionDefinitionHeightRange(definition);
                    int32_t    resolvedMinHeight{};
                    int32_t    resolvedMaxHeight{};
                    if (auto const rangeIt = profile.heightRanges.find(dimId); rangeIt != profile.heightRanges.end()) {
                        resolvedMinHeight = rangeIt->second.minimum;
                        resolvedMaxHeight = rangeIt->second.maximum;
                    } else if (packetRange) {
                        resolvedMinHeight = packetRange->first;
                        resolvedMaxHeight = packetRange->second;
                        profile.heightRanges.emplace(
                            dimId,
                            core::replay::RecordedDimensionHeightRange{resolvedMinHeight, resolvedMaxHeight}
                        );
                    } else {
                        detail::getLogger().warn(
                            "Skipping recorded custom dimension '{}' (id={}) with invalid height range",
                            name,
                            dimId
                        );
                        return;
                    }

                    auto& recorded       = profile.customDimensions[dimId];
                    recorded.dimensionId = dimId;
                    recorded.name        = name;
                    recorded.minHeight   = resolvedMinHeight;
                    recorded.maxHeight   = resolvedMaxHeight;
                    copyDimensionDefinition(recorded.definition, definition);
                    detail::applyDimensionDefinitionFields(
                        recorded.definition,
                        recorded.minHeight,
                        recorded.maxHeight,
                        game::compat::makeDimensionType(dimId)
                    );
                    profile.names.insert_or_assign(dimId, name);
                } else {
                    (void)name;
                    (void)definition;
                }
            }(def);
        }
    }
}

void WindowsReplayBackend::applyRecordedDimensionDataToClient() {
    if (!mNetworkHandler) return;

    constexpr auto packetId      = MinecraftPacketIds::DimensionDataPacket;
    constexpr auto packetIdValue = static_cast<uint16_t>(packetId);
    for (auto& entry : mReplayDimensionDataPayloads) {
        if (entry.applied) continue;
        if (applyGamePacketInternal(packetId, entry.payload)) {
            entry.applied = true;
        } else {
            detail::getLogger().warn("Unable to pre-apply recorded DimensionDataPacket to replay client");
        }
    }
    (void)packetIdValue;

    if (!mReplayPlayer) return;
    auto const profile = mReplayDimensionProfile.load(std::memory_order_acquire);
    if (!profile) return;

    auto& clientLevel = mReplayPlayer->getLevel();
    for (auto const& [dimId, custom] : profile->customDimensions) {
        (void)dimId;
        registerCustomDimension(clientLevel, custom, "client");
    }
}

void WindowsReplayBackend::registerCustomDimension(
    Level&                                                 level,
    ReplayDimensionProfile::RecordedCustomDimension const& custom,
    std::string_view                                       side
) {
    if (custom.dimensionId < detail::kFirstCustomDimensionId
        || custom.dimensionId >= std::numeric_limits<uint16_t>::max() || custom.name.empty()) {
        return;
    }

    auto&      dimMgr     = level.getDimensionManager();
    auto const targetType = game::compat::makeDimensionType(custom.dimensionId);

    [&](auto& mgr) {
        if constexpr (requires(std::string const& name, DimensionType dimType) {
                          mgr.mDimensionDefinitionGroup;
                          mgr.mDimensionNameIdStore;
                          mgr._registerCustomDimensionWithFactory(name, dimType);
                      }) {
            auto const dimIdType   = DimensionIdType{static_cast<uint16_t>(custom.dimensionId)};
            auto*      nameIdStore = resolveDimensionNameIdStore(mgr.mDimensionNameIdStore.get().get());

            if (nameIdStore) {
                bool nameMatched = false;
                bool idMatched   = false;
                if (auto const nameIt = nameIdStore->mNameIdMap.mRight.find(custom.name);
                    nameIt != nameIdStore->mNameIdMap.mRight.end()) {
                    if (game::compat::dimensionIdValue(nameIt->second) != game::compat::dimensionIdValue(dimIdType)) {
                        detail::getLogger().warn(
                            "Skipping custom dimension '{}' (id={}) on replay {}: name already mapped to id={}",
                            custom.name,
                            custom.dimensionId,
                            side,
                            game::compat::dimensionIdValue(nameIt->second)
                        );
                        return;
                    }
                    nameMatched = true;
                }
                if (auto const idIt = nameIdStore->mNameIdMap.mLeft.find(dimIdType);
                    idIt != nameIdStore->mNameIdMap.mLeft.end()) {
                    if (idIt->second != custom.name) {
                        detail::getLogger().warn(
                            "Skipping custom dimension '{}' (id={}) on replay {}: id already mapped to '{}'",
                            custom.name,
                            custom.dimensionId,
                            side,
                            idIt->second
                        );
                        return;
                    }
                    idMatched = true;
                }
                if (nameMatched && idMatched) {
                    return;
                }
            }

            auto [it, inserted] = mgr.mDimensionDefinitionGroup->mDimensionDefinitions.get().try_emplace(custom.name);
            if (inserted) {
                copyDimensionDefinition(it->second, custom.definition);
                detail::applyDimensionDefinitionFields(it->second, custom.minHeight, custom.maxHeight, targetType);
            } else {
                detail::getLogger().debug(
                    "Dimension definition for '{}' (id={}) was already present on replay {}",
                    custom.name,
                    custom.dimensionId,
                    side
                );
            }

            if (nameIdStore && !nameIdStore->mNameIdMap.contains(custom.name)
                && !nameIdStore->mNameIdMap.contains(dimIdType)) {
                nameIdStore->mNameIdMap.emplace(custom.name, dimIdType);
                auto const nextCustom = game::compat::dimensionIdValue(nameIdStore->mNextCustomId);
                auto const maxId      = game::compat::dimensionIdValue(nameIdStore->mMaxId);
                auto const dimIdVal   = game::compat::dimensionIdValue(dimIdType);
                if (nextCustom <= dimIdVal && dimIdVal < maxId && dimIdVal < std::numeric_limits<uint16_t>::max()) {
                    nameIdStore->mNextCustomId = DimensionIdType{static_cast<uint16_t>(dimIdVal + 1)};
                }
            }

            mgr._registerCustomDimensionWithFactory(custom.name, targetType);
            detail::getLogger().info(
                "Registered replay custom dimension '{}' (id={}, height=[{}, {})) on replay {}",
                custom.name,
                custom.dimensionId,
                custom.minHeight,
                custom.maxHeight,
                side
            );
        } else {
            (void)mgr;
            (void)targetType;
            detail::getLogger().debug(
                "Skipping custom dimension '{}' (id={}) registration on replay {}: unsupported DimensionManager layout",
                custom.name,
                custom.dimensionId,
                side
            );
        }
    }(dimMgr);
}

void WindowsReplayBackend::onLevelJoined(Player& player) {
    if (!mActive) return;
    if (!isReplayLevel(player.getLevel())) {
        detail::getLogger().error(
            "The replay world did not open; replay cancelled (joinedLevelId={}, expectedLevelId={})",
            player.getLevel().getLevelId(),
            mReplayLevelId
        );
        mPendingRestoreTickAfterReload.reset();
        if (mEngine) {
            mEngine->requestStop();
        } else {
            leaveReplayWorld();
        }
        return;
    }

    allowServerSubTicks(4);
    mClientThreadId.store(std::this_thread::get_id(), std::memory_order_release);
    mReplayWorldJoined.store(true, std::memory_order_release);
    mReplayPlayer = &player;
    if (!refreshReplayPlayer()) {
        detail::getLogger().error("Replay player is unavailable immediately after joining the replay world");
    }

    auto& level = player.getLevel();
    detail::lockReplayWorldRules(level.getGameRules());
    level.getLevelData().setDaylightCycle(DaylightCycle::LockTime);
    visuals::setReplayWorldEnvActive(true);
    enforceReplayWorldTime();

    if (mPendingRestoreTickAfterReload) {
        int const restoreTick = *mPendingRestoreTickAfterReload;
        mPendingRestoreTickAfterReload.reset();
        if (mEngine) {
            mEngine->requestSeek(restoreTick);
        } else if (mSession) {
            mSession->requestSeek(restoreTick);
        }
    }
}

void WindowsReplayBackend::onLevelStartJoin() {
    mScreenModel.reset();
    if (mActive && mReplayWorldJoined) {
        if (mEngine) {
            mEngine->requestStop();
        } else {
            leaveReplayWorld();
        }
        return;
    } else if (!mActive && mPendingReload) {
        detail::getLogger().info("Cancelling pending replay reload because another world join started");
        clearPendingReloadState();
    }
    clearNetworkContext();
}

void WindowsReplayBackend::onLevelExit() {
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();
    if (mReplayLevelId.empty()) return;
    if (mCleanupState == CleanupState::None) {
        if (!mActive || !mReplayWorldJoined) return;
        mCleanupState = CleanupState::ReadyToDelete;
    } else if (mCleanupState == CleanupState::WaitingForExit) {
        mCleanupState = CleanupState::ReadyToDelete;
    } else {
        return;
    }

    clearReplayData();
    mReplayWorldJoined = false;
    mCleanupWaitTicks  = 0;
    if (mEngine) {
        mEngine->requestStop();
    }
}

void WindowsReplayBackend::onLevelJoinCancelled() {
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();
    mPendingRestoreTickAfterReload.reset();
    if (mReplayLevelId.empty() || mReplayWorldJoined) return;
    if (mCleanupState == CleanupState::None) {
        if (!mActive) return;
        mCleanupState = CleanupState::ReadyToDelete;
    } else if (mCleanupState == CleanupState::WaitingForExit) {
        mCleanupState = CleanupState::ReadyToDelete;
    } else {
        return;
    }

    clearReplayData();
    mCleanupWaitTicks = 0;
    if (mEngine) {
        mEngine->requestStop();
    }
}

bool WindowsReplayBackend::tryStartPendingReload(ClientInstance& client) {
    if (!mPendingReload || mActive || !mReplayLevelId.empty()) {
        return false;
    }

    auto const now = std::chrono::steady_clock::now();
    bool const showingBlockingScreen =
        client.isShowingLoadingScreen() || client.isShowingProgressScreen() || client.isShowingWorldProgressScreen();
    if (showingBlockingScreen) {
        mPendingReload->readySince.reset();
    } else if (!mPendingReload->readySince) {
        mPendingReload->readySince = now;
    }

    auto const   sceneStackHolder = client.getCurrentSceneStack();
    ISceneStack* sceneStack       = sceneStackHolder.get();
    auto const   topScene         = client.getTopSceneType();
    bool const   onStartMenu =
        (static_cast<uint32_t>(topScene) & static_cast<uint32_t>(ui::SceneType::StartMenuScene)) != 0;
    bool const startMenuOnStack  = sceneStack && sceneStack->isOnSceneStack(ui::SceneType::StartMenuScene);
    int const  scheduledPopCount = sceneStack ? sceneStack->getScheduledPopCount() : 0;
    bool const popRateLimited =
        mPendingReload->lastPopAt
        && ((now - *mPendingReload->lastPopAt) < std::chrono::milliseconds(core::replay::kPendingReloadPopCooldownMs));
    int64_t const elapsedMs =
        (!showingBlockingScreen && mPendingReload->readySince)
            ? std::chrono::duration_cast<std::chrono::milliseconds>(now - *mPendingReload->readySince).count()
            : 0;

    core::replay::PendingReloadInputs const inputs{
        .showingBlockingScreen = showingBlockingScreen,
        .onStartMenu           = onStartMenu,
        .startMenuOnStack      = startMenuOnStack,
        .scheduledPopCount     = scheduledPopCount,
        .screenModelReady      = !mScreenModel.expired(),
        .popRateLimited        = popRateLimited,
        .elapsedMs             = elapsedMs,
    };

    switch (core::replay::evaluatePendingReload(inputs)) {
    case core::replay::PendingReloadAction::PopToStartMenu:
        mPendingReload->lastPopAt = now;
        detail::getLogger().info(
            "Returning to start menu to complete replay reload (topScene=0x{:x})",
            static_cast<uint32_t>(topScene)
        );
        sceneStack->popScreensBackTo(ui::SceneType::StartMenuScene);
        return false;
    case core::replay::PendingReloadAction::StartReplay: {
        auto reloadPath = std::move(mPendingReload->replayPath);
        mPendingReload.reset();
        bool started = false;
        if (mEngine) {
            started = mEngine->start(reloadPath);
        } else if (mSession) {
            started = mSession->start(reloadPath);
        }
        if (!started) {
            mPendingRestoreTickAfterReload.reset();
        }
        return true;
    }
    case core::replay::PendingReloadAction::AbortTimeout:
        detail::getLogger().error(
            "Aborting pending replay reload after timeout (topScene=0x{:x}, startMenuOnStack={}, "
            "screenModelExpired={})",
            static_cast<uint32_t>(topScene),
            startMenuOnStack,
            mScreenModel.expired()
        );
        clearPendingReloadState();
        return false;
    case core::replay::PendingReloadAction::Wait:
        return false;
    }
    return false;
}

void WindowsReplayBackend::tryFinalizeWorldCleanup() {
    auto client = playback::game::clientInstance();
    if (!client || !client->isLeaveGameDone() || client->hasLevel() || client->isWorldActive()) return;

    auto& game = client->getMinecraftGame_DEPRECATED();
    if (game.isInServer() || game.getServerInstance()) return;

    auto& cache          = game.getLevelListCache();
    auto  basePathBuffer = cache.getBasePath();
    auto  worldsPath     = std::filesystem::path(basePathBuffer.get());

    if (mCleanupState == CleanupState::None) {
        if (tryStartPendingReload(*client) || hasPendingReload()) return;
        if (mActive || !mReplayLevelId.empty() || mOrphanReplayWorldsScanned) return;

        std::error_code ec;
        auto            entries = std::filesystem::directory_iterator(worldsPath, ec);
        if (ec) {
            if (mCleanupWaitTicks++ == 0) {
                detail::getLogger().error("Unable to scan for orphaned replay worlds: {}", ec.message());
            }
            return;
        }

        for (auto const& entry : entries) {
            if (!entry.is_directory(ec)) {
                if (ec) break;
                continue;
            }

            auto levelId = entry.path().filename().string();
            if (!isValidReplayLevelId(levelId)) continue;

            detail::getLogger().debug("Found orphaned replay world {}; scheduling removal", levelId);
            mReplayLevelId    = std::move(levelId);
            mCleanupState     = CleanupState::ReadyToDelete;
            mCleanupWaitTicks = 0;
            break;
        }
        if (ec) {
            detail::getLogger().error("Unable to finish scanning for orphaned replay worlds: {}", ec.message());
            return;
        }
        if (mCleanupState == CleanupState::None) {
            mOrphanReplayWorldsScanned = true;
            mCleanupWaitTicks          = 0;
            return;
        }
    }

    if (mCleanupState == CleanupState::WaitingForExit) {
        mCleanupState      = CleanupState::ReadyToDelete;
        mReplayWorldJoined = false;
        mCleanupWaitTicks  = 0;
    }

    if (!isValidReplayLevelId(mReplayLevelId)) {
        if (mCleanupWaitTicks++ == 0) {
            detail::getLogger().error("Refusing to remove invalid replay world id {}", mReplayLevelId);
        }
        return;
    }

    auto worldPath = worldsPath / mReplayLevelId;

    std::error_code ec;
    bool            worldFilesExist = std::filesystem::exists(worldPath, ec);
    if (ec) {
        if (mCleanupWaitTicks++ == 0) {
            detail::getLogger().error("Unable to inspect replay world {}: {}", mReplayLevelId, ec.message());
        }
        return;
    }

    bool levelIsCached = cache.hasLevelWithId(mReplayLevelId);
    if (!levelIsCached && !worldFilesExist) {
        detail::getLogger().debug("Removed replay world {}", mReplayLevelId);
        finishWorldCleanup();
        (void)tryStartPendingReload(*client);
        return;
    }

    if (mCleanupState == CleanupState::ReadyToDelete) {
        detail::getLogger().debug("Removing replay world {}", mReplayLevelId);
        mCleanupState     = CleanupState::DeleteIssued;
        mCleanupWaitTicks = 0;
        try {
            cache.deleteLevel(mReplayLevelId);
        } catch (std::exception const& e) {
            detail::getLogger().error("Unable to remove replay world {}: {}", mReplayLevelId, e.what());
        } catch (...) {
            detail::getLogger().error("Unable to remove replay world {}", mReplayLevelId);
        }
        return;
    }

    ++mCleanupWaitTicks;
    if (mCleanupWaitTicks == REPLAY_WORLD_DELETE_TIMEOUT_TICKS) {
        detail::getLogger().error("Replay world {} still exists after deletion was requested", mReplayLevelId);
    }
}

void WindowsReplayBackend::updateControlPlane() {
    mClientThreadId.store(std::this_thread::get_id(), std::memory_order_release);
    processPendingBlockPick();
    tryFinalizeWorldCleanup();
    if (!mActive || !mReplayWorldJoined || !pendingReplayDimension()) return;

    try {
        CompatSnapshotGuard compatScope{*this};
        auto                request = mDimensionTransition.request();
        if (!request) throw std::runtime_error("Replay dimension transition lost its server request");

        processPendingDimensionTransition();
    } catch (std::exception const& e) {
        detail::getLogger().error("Replay control plane failed: {}", e.what());
        mReplayFailed = true;
        if (mEngine) {
            mEngine->requestStop();
        } else {
            leaveReplayWorld();
        }
    } catch (...) {
        detail::getLogger().error("Replay control plane failed");
        mReplayFailed = true;
        if (mEngine) {
            mEngine->requestStop();
        } else {
            leaveReplayWorld();
        }
    }
}

void WindowsReplayBackend::captureNetworkContext(LegacyClientNetworkHandler& handler) {
    if (mNetworkHandler == &handler) return;

    mNetworkHandler = &handler;
}

void WindowsReplayBackend::clearNetworkContext() { mNetworkHandler = nullptr; }

} // namespace playback::platform::windows::replay
