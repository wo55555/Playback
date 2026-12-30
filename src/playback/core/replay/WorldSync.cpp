#include "playback/core/replay/WorldSync.h"

#include "playback/core/events/LifecycleBus.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/replay/ReplayReloadState.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/io/ReplayPackArchive.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/model/PacketIds.h"
#include "playback/utils/PathUtf8.h"
#include "playback/game/System.h"
#include "playback/utils/Log.h"
#include <stdexcept>

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace playback::core::replay {
namespace {

using PackStatus = ServerResourcePackStatus;
namespace packs = playback::core::io::packs;
using namespace std::chrono_literals;

constexpr float kLeaveSettleSec   = 0.4f;
constexpr float kLaunchSettleSec  = 0.5f;
constexpr float kDeleteGraceSec   = 1.0f;
constexpr float kLeaveTimeoutSec  = 30.0f;
constexpr float kAwaitLaunchCancelTimeoutSec = 10.0f;
constexpr float kShutdownLaunchCancelTimeoutSec = 3.0f;
constexpr float kLeaveHardTimeoutSec = 35.0f;
constexpr float kLaunchTimeoutSec = 120.0f;
constexpr float kDeleteTimeoutSec               = 30.0f;
constexpr float kDeleteFailedBackoffSec         = 1.0f;
constexpr float kCleanupWaitLogIntervalSec      = 5.0f;
constexpr int   kMaxDeleteFailedAttempts        = 5;
constexpr float kMaxTickDtSec                   = 0.25f;
constexpr auto  kOrphanSweepBusyRetryInterval   = 500ms;
constexpr auto  kOrphanSweepFailedRetryInterval = 1000ms;
constexpr int   kOrphanSweepMaxFailedAttempts   = 5;

bool sameSession(game::WorldGuard const& a, game::WorldGuard const& b) {
    return a.generation == b.generation && a.sessionId == b.sessionId;
}

bool outsideWorld(game::SessionState const& session) { return !session.inWorld && !session.inServer; }

bool inNonReplayWorld(game::SessionState const& session) {
    return session.inServer || (session.inWorld && !session.levelId.empty() && !isReplayWorldId(session.levelId));
}

bool canDelete(game::SessionState const& session) {
    return outsideWorld(session) && session.leaveDone && !session.localServerBusy;
}

PendingReloadInputs menuInputs(game::SessionState const& session) {
    return {
        .showingBlockingScreen = session.loadingScreenVisible,
        .onStartMenu           = session.onStartMenu,
        .startMenuOnStack      = session.startMenuOnStack,
        .scheduledPopCount     = session.scheduledPopCount,
        .screenModelReady      = session.screenModelReady,
    };
}

bool reject(std::string* error, std::string_view reason) {
    if (error) *error = reason;
    return false;
}

// Match the manual pack identities captured by WorldCapture. Never use packet strings as paths.
std::vector<game::ResourcePackEntry> declaredPacks(std::string_view payload, bool info) {
    format::ByteBuffer buf(payload);
    if (info) {
        auto mode = buf.getByte();
        if (!mode || mode.value() >= 5 || (mode.value() && !buf.getBool())) return {};
        constexpr size_t header = 4 + 16 + 3 * sizeof(uint32_t) + 1;
        if (buf.mReadPointer + header > payload.size()) return {};
        buf.mReadPointer += header;
    }
    auto count = buf.getUnsignedVarInt();
    if (!count || count.value() > 4096) return {};
    std::vector<game::ResourcePackEntry> entries;
    for (uint32_t i = 0; i < count.value(); ++i) {
        std::string uuid;
        if (info) {
            game::UuidBytes bytes{};
            for (auto offset : {0, 8}) {
                auto half = buf.getUnsignedInt64();
                if (!half) return {};
                for (int j = 0; j < 8; ++j) bytes[offset + 7 - j] = static_cast<uint8_t>(half.value() >> (8 * j));
            }
            uuid = protocol::formatUuidString(bytes);
        } else {
            auto id = buf.getString(36);
            if (!id || id.value().size() != 36) return {};
            uuid = packs::lowercase(id.value());
        }
        auto version = buf.getString(256);
        if (!version || version.value().empty()) return {};
        if (info && (!buf.getUnsignedInt64() || !buf.getString(32768) || !buf.getString(32768)
                     || !buf.getString(32768) || !buf.getBool() || !buf.getBool() || !buf.getBool())) return {};
        if (!buf.getString(32768)) return {};
        entries.push_back({std::move(uuid), version.value(), {}, i});
    }
    return entries;
}

bool resolveCachedPacks(
    std::vector<game::ResourcePackEntry>& entries,
    std::vector<game::ResourcePackEntry> const& active,
    std::filesystem::path const& cache
) {
    if (entries.empty()) return false;
    std::erase_if(entries, [&](auto const& entry) {
        auto const key = packs::packKey(entry.uuid, entry.version);
        return std::ranges::any_of(active, [&](auto const& pack) { return packs::packKey(pack.uuid, pack.version) == key; });
    });
    if (entries.empty()) return true;
    if (cache.empty()) return false;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(cache / "replay_cache", ec), end; !ec && it != end; it.increment(ec)) {
        auto const& root = it->path();
        std::error_code check;
        if (!std::filesystem::is_regular_file(root / "complete", check)) continue;
        for (auto& entry : entries) {
            if (!entry.path.empty()) continue;
            auto const key = packs::packKey(entry.uuid, entry.version);
            auto const dir = root / "embedded" / packs::folderFor(key);
            if (packs::manifestKey(dir) == key) entry.path = util::pathToUtf8(dir);
        }
    }
    return std::ranges::all_of(entries, [](auto const& entry) { return !entry.path.empty(); });
}

struct ReturnToStartTracking {
    WorldSync::TimePoint                armedAt{};
    std::optional<WorldSync::TimePoint> postExitStartedAt{};
    bool                                loggedAny{};
    std::string                         screenName;
    bool                                outsideWorld{};
    bool                                leaveDone{};
    bool                                loadingScreenVisible{};
    bool                                startMenuOnStack{};
    std::int32_t                        scheduledPopCount{};
    ReturnToStartAction                 action{ReturnToStartAction::Wait};
};

std::mutex& returnToStartTrackingMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<WorldSync const*, ReturnToStartTracking>& returnToStartTrackingMap() {
    static std::unordered_map<WorldSync const*, ReturnToStartTracking> map;
    return map;
}

void clearReturnToStartTracking(WorldSync const* self) {
    std::lock_guard lock(returnToStartTrackingMutex());
    returnToStartTrackingMap().erase(self);
}

void resetReturnToStartTracking(WorldSync const* self, WorldSync::TimePoint armedAt) {
    std::lock_guard lock(returnToStartTrackingMutex());
    returnToStartTrackingMap()[self] = ReturnToStartTracking{.armedAt = armedAt, .screenName = {}};
}

char const* returnToStartActionName(ReturnToStartAction action) noexcept {
    switch (action) {
    case ReturnToStartAction::Wait:
        return "Wait";
    case ReturnToStartAction::PopToStartMenu:
        return "PopToStartMenu";
    case ReturnToStartAction::Finish:
        return "Finish";
    }
    return "Unknown";
}

struct PendingSimulationMode {
    game::SimulationMode mode{};
    std::string          lastError{};
};

std::mutex& pendingSimulationModeMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<WorldSync const*, PendingSimulationMode>& pendingSimulationModeMap() {
    static std::unordered_map<WorldSync const*, PendingSimulationMode> map;
    return map;
}

void clearPendingSimulationMode(WorldSync const* self) {
    std::lock_guard lock(pendingSimulationModeMutex());
    pendingSimulationModeMap().erase(self);
}

bool setPendingSimulationMode(WorldSync const* self, game::SimulationMode const& mode, std::string const& reason) {
    std::lock_guard lock(pendingSimulationModeMutex());
    auto&           entry = pendingSimulationModeMap()[self];
    bool const      isNew = entry.lastError != reason;
    entry.mode            = mode;
    entry.lastError       = reason;
    return isNew;
}

enum class CleanupDeleteState : std::uint8_t {
    None,
    Pending,
    ActiveGuard,
    Unavailable,
    Failed,
};

struct CleanupTracking {
    float              nextDeleteAttemptAt{};
    float              nextLogAt{};
    int                failedAttempts{};
    bool               loggedTimeout{};
    std::string        lastError;
    CleanupDeleteState lastState{CleanupDeleteState::None};
};

std::mutex& cleanupTrackingMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<WorldSync const*, CleanupTracking>& cleanupTrackingMap() {
    static std::unordered_map<WorldSync const*, CleanupTracking> map;
    return map;
}

void clearCleanupTracking(WorldSync const* self) {
    std::lock_guard lock(cleanupTrackingMutex());
    cleanupTrackingMap().erase(self);
}

CleanupTracking& cleanupTrackingForTick(WorldSync const* self) {
    std::lock_guard lock(cleanupTrackingMutex());
    return cleanupTrackingMap()[self];
}

std::optional<game::SimulationMode> peekPendingSimulationMode(WorldSync const* self) {
    std::lock_guard lock(pendingSimulationModeMutex());
    auto const      it = pendingSimulationModeMap().find(self);
    if (it == pendingSimulationModeMap().end()) return std::nullopt;
    return it->second.mode;
}

struct AckFallbackReadyKey {
    std::uint64_t sessionId{};
    std::int32_t  dimensionId{-1};
};

std::mutex& ackFallbackReadyMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<WorldSync const*, AckFallbackReadyKey>& ackFallbackReadyMap() {
    static std::unordered_map<WorldSync const*, AckFallbackReadyKey> map;
    return map;
}

void clearAckFallbackReady(WorldSync const* self) {
    std::lock_guard lock(ackFallbackReadyMutex());
    ackFallbackReadyMap().erase(self);
}

void setAckFallbackReady(WorldSync const* self, std::uint64_t sessionId, std::int32_t dimensionId) {
    std::lock_guard lock(ackFallbackReadyMutex());
    ackFallbackReadyMap()[self] = AckFallbackReadyKey{.sessionId = sessionId, .dimensionId = dimensionId};
}

bool hasAckFallbackReady(WorldSync const* self, std::uint64_t sessionId, std::int32_t dimensionId) {
    std::lock_guard lock(ackFallbackReadyMutex());
    auto const      it = ackFallbackReadyMap().find(self);
    return it != ackFallbackReadyMap().end() && it->second.sessionId == sessionId
        && it->second.dimensionId == dimensionId;
}

std::mutex& clearFailureOnIdleMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<WorldSync const*, bool>& clearFailureOnIdleMap() {
    static std::unordered_map<WorldSync const*, bool> map;
    return map;
}

void setClearFailureOnIdle(WorldSync const* self) {
    std::lock_guard lock(clearFailureOnIdleMutex());
    clearFailureOnIdleMap()[self] = true;
}

void clearFailureOnIdle(WorldSync const* self) {
    std::lock_guard lock(clearFailureOnIdleMutex());
    clearFailureOnIdleMap().erase(self);
}

bool takeClearFailureOnIdle(WorldSync const* self) {
    std::lock_guard lock(clearFailureOnIdleMutex());
    return clearFailureOnIdleMap().erase(self) != 0;
}

thread_local bool gInFailureLeave = false;

struct ScopedFailureLeave {
    bool prev;
    ScopedFailureLeave() noexcept : prev(gInFailureLeave) { gInFailureLeave = true; }
    ~ScopedFailureLeave() noexcept { gInFailureLeave = prev; }
};

} // namespace

WorldSync::WorldSync(game::Context& context) : WorldSync(game::host(context)) {}

WorldSync::WorldSync(game::IPlatformHost& host) : mHost(host) {}

WorldSync::~WorldSync() {
    clearAckFallbackReady(this);
    clearPendingSimulationMode(this);
    clearReturnToStartTracking(this);
    clearCleanupTracking(this);
    clearFailureOnIdle(this);
    clearLaunchConfig();
    if (isDimensionTransitionPending()) resetDimensionTracking();
}

void WorldSync::report(game::Status const& status) const {
    if (auto const* error = game::errorOf(status)) {
        log::warn(mHost.context(), error->primitive + ": " + error->reason);
    }
}

WorldSync::Phase WorldSync::phase() const noexcept { return mPhase.load(); }

bool WorldSync::hasJoinedReplayWorld() const noexcept { return phase() == Phase::Active; }

void WorldSync::setPhase(Phase next) {
    mElapsed               = 0.0f;
    mSettled               = 0.0f;
    mDeleteDispatched      = false;
    mPhase                 = next;
    publishReplayIsolation();
}

void WorldSync::publishReplayIsolation() {
    setSimulationMode(peekPendingSimulationMode(this).value_or(mSimulation));
}
void WorldSync::setSimulationMode(game::SimulationMode mode) {
    bool const dimTransition = isDimensionTransitionPending();
    auto const session         = mHost.clientSession().sessionState();
    bool const allowLiveServer = playback::core::replay::isNonSpectatorInteractiveSession(session, mode);
    mode.joined                     = hasJoinedReplayWorld();
    mode.isolated                   = mode.joined || phase() == Phase::Launching;
    mode.dimensionTransitionPending = dimTransition;
    mode.suppressServerSubTick      = mode.joined && !dimTransition && !allowLiveServer;
    if (allowLiveServer) mode.levelPaused = false;
    auto status                     = mHost.clientSession().setSimulationMode(mode);
    if (game::isOk(status)) {
        mSimulation = mode;
        clearPendingSimulationMode(this);
    } else if (auto const* err = game::errorOf(status); err && err->code != game::ErrorCode::InvalidArgument) {
        if (setPendingSimulationMode(this, mode, err->reason)) report(status);
    } else {
        clearPendingSimulationMode(this);
        report(status);
    }
}

bool WorldSync::matchesLaunch(game::SessionState const& session) const {
    return session.inWorld && !session.inServer && session.guard.sessionId
        && session.guard.generation == mPreviousGuard.generation
        && (!mPreviousGuard.sessionId || session.guard.sessionId != mPreviousGuard.sessionId)
        && !mLaunch.levelId.empty() && session.levelId == mLaunch.levelId;
}

bool WorldSync::matchesActive(game::SessionState const& session) const {
    return hasJoinedReplayWorld() && sameSession(session.guard, mJoinedGuard) && matchesLaunch(session);
}

game::WorldGuard WorldSync::activeGuard() const {
    auto const session = mHost.clientSession().sessionState();
    return matchesActive(session) ? session.guard : game::WorldGuard{};
}

std::optional<std::int32_t> WorldSync::currentDimensionId() const {
    auto const session = mHost.clientSession().sessionState();
    if (!matchesActive(session) || !session.playerAvailable || session.guard.dimensionId < 0) return std::nullopt;
    return session.guard.dimensionId;
}

ReplayWorldState WorldSync::worldState() const {
    auto const session = mHost.clientSession().sessionState();
    auto const current = phase();
    bool const closing = current == Phase::Leaving || current == Phase::CleaningUp;

    ReplayWorldState state;
    state.active       = current != Phase::Idle && current != Phase::Failed;
    state.joined       = matchesActive(session);
    state.networkReady = session.networkReady;
    state.failed       = mSessionFailed || dimensionTransitionFailed() || current == Phase::Failed;
    bool ackFallbackReady = false;
    if (state.joined) {
        if (session.worldReady) {
            clearAckFallbackReady(this);
        } else {
            ackFallbackReady = session.guard.sessionId != 0 && session.guard.dimensionId >= 0
                            && hasAckFallbackReady(this, session.guard.sessionId, session.guard.dimensionId)
                            && session.inWorld && session.playerAvailable && session.clientAvailable
                            && session.readyToRender && !session.loadingScreenVisible;
        }
    }
    state.ready = state.joined && (session.worldReady || ackFallbackReady) && state.networkReady && !state.failed
               && !mBootstrap;
    state.dimensionTransitionPending = isDimensionTransitionPending();
    state.transitioning              = state.active && (!state.ready || state.dimensionTransitionPending);
    if (current == Phase::Launching) state.statusBanner = i18n::tr("android.hud.openingReplay");
    if (closing) state.statusBanner = i18n::tr("android.hud.closingReplay");
    return state;
}

bool WorldSync::onArchiveOpened(ReplayArchiveContext const& archive, std::string* error) {
    protocol::WorldConfigurationStore config;
    std::string_view info, stack;
    for (auto const& packet : archive.initialConfigPackets) {
        using namespace protocol::PacketIds;
        if (packet.packetId == ResourcePacksInfo) info = packet.payload;
        if (packet.packetId == ResourcePackStack) stack = packet.payload;
        if (packet.packetId == StartGame && !config.setStartGamePacket(packet.payload, error)) return false;
        if (packet.packetId == ItemRegistryPacket && !config.setItemRegistryPacket(packet.payload, error)) return false;
        if (packet.packetId == DimensionDataPacket && !config.setDimensionDataPacket(packet.payload, error))
            return false;
    }
    std::vector<protocol::DimensionProfile> profiles;
    for (auto const& ctx : archive.snapshotContexts) {
        if (!ctx.dimensionMinHeight && !ctx.dimensionMaxHeight && ctx.dimensionId < protocol::kFirstCustomDimensionId) {
            if (!ctx.dimensionName.empty())
                profiles.push_back({ctx.dimensionId, ctx.dimensionName, config.resolveHeightBounds(ctx.dimensionId)});
            continue;
        }
        profiles.push_back({
            ctx.dimensionId,
            ctx.dimensionName,
            {ctx.dimensionMinHeight,
                            ctx.dimensionMaxHeight,
                            ctx.dimensionId >= protocol::kFirstCustomDimensionId,
                            ctx.degradedDimensionRange}
        });
    }
    if (!config.applyRecordedDimensions(profiles, error)) return false;
    mConfig            = std::move(config);
    mResourcePacksInfo = std::string(info);
    mResourcePackStack = std::string(stack);
    mPersistent        = archive.usingPersistentChunks;
    mTargetDimension = archive.snapshotContexts.empty() ? 0 : archive.snapshotContexts.front().dimensionId;
    mArchivePath     = archive.filePath;
    mArchiveHasPacks = archive.hasServerResourcePacks;
    mDeclaredPacks   = declaredPacks(stack, false);
    if (mDeclaredPacks.empty() && !stack.empty() && static_cast<uint8_t>(stack.front()) <= 1)
        mDeclaredPacks = declaredPacks(stack.substr(1), false);
    if (mDeclaredPacks.empty()) mDeclaredPacks = declaredPacks(info, true);
    mPackStatus      = mArchiveHasPacks && !mHost.clientSession().capabilityBits().has(game::CapBit::ResourcePacks)
                         ? PackStatus::Unavailable
                         : PackStatus::None;
    return true;
}

PackStatus WorldSync::serverResourcePackStatus() const noexcept { return mPackStatus.load(); }

bool WorldSync::reloadReplayResourcePacks(std::filesystem::path const& replayFile, std::string* error) {
    if (error) error->clear();
    auto unmount    = [&] {
        if (mPacksInUse) {
            auto status = mHost.system().unmountResourcePacks();
            if (!game::isOk(status)) {
                report(status);
                return false;
            }
            mPacksInUse = false;
        }
        if (!mMountDir.empty()) packs::releaseReplayPackMount(std::exchange(mMountDir, {}), mPackRoot);
        return true;
    };
    bool localFallback = false;
    mPackStatus = PackStatus::Failed;
    try {
        if (!unmount()) return reject(error, "Could not release replay packs");
        if (replayFile.empty() || !mArchiveHasPacks) {
            mPackStatus = mArchiveHasPacks ? PackStatus::Skipped : PackStatus::None;
            return true;
        }
        if (!mHost.clientSession().capabilityBits().has(game::CapBit::ResourcePacks)) {
            mPackStatus = PackStatus::Unavailable;
            return true;
        }
        auto indexResult = packs::readEmbeddedPackIndex(replayFile);
        localFallback    = indexResult.status == packs::EmbeddedPackIndexStatus::NotFound;
        auto paths       = mHost.system().storagePaths();
        mPackRoot        = game::isOk(paths) ? util::utf8ToPath(std::get<0>(paths).cache) : std::filesystem::path{};
        if (localFallback) {
            log::warn(mHost.context(), "No resource_packs/index.json; checking active and cached server packs");
            mPackStatus = PackStatus::Skipped;
            auto active = mHost.system().activeResourcePacks();
            auto entries = mDeclaredPacks;
            if (!game::isOk(active)) return true;
            bool const resolved = resolveCachedPacks(entries, std::get<0>(active), mPackRoot);
            if (!resolved) {
                if (mResourcePacksInfo.empty() || mResourcePackStack.empty()) return true;
                // Keep local hits mounted while the launch driver probes the game's download cache.
                std::erase_if(entries, [](auto const& pack) { return pack.path.empty(); });
            }
            if (!entries.empty()) {
                mPacksInUse = true;
                auto result = mHost.system().mountResourcePacks(entries);
                if (!game::isOk(result) || !std::get<0>(result).allMounted || !std::get<0>(result).failures.empty())
                    throw std::runtime_error("Could not mount cached server packs");
            }
            if (resolved) mPackStatus = PackStatus::Loaded;
            return true;
        }
        if (indexResult.status == packs::EmbeddedPackIndexStatus::Malformed
            || indexResult.status == packs::EmbeddedPackIndexStatus::Empty) {
            throw std::runtime_error("Malformed or empty resource_packs/index.json");
        }
        if (indexResult.status != packs::EmbeddedPackIndexStatus::Ok) {
            throw std::runtime_error("Cannot read resource_packs/index.json: " + indexResult.error);
        }
        if (mPackRoot.empty()) return reject(error, "Missing pack cache path");
        packs::InspectedEmbeddedPacks index{std::move(indexResult.indexText), std::move(indexResult.index)};
        auto mount = packs::materializeReplayPackMount(replayFile, index, mPackRoot);
        if (!mount) return reject(error, "Could not prepare embedded packs");
        mMountDir   = mount->mountDir;
        auto active = mHost.system().activeResourcePacks();
        if (auto failure = game::errorOf(active)) throw std::runtime_error(failure->reason);
        std::vector<game::ResourcePackEntry> entries;
        for (auto const& pack : index.index.packs) {
            auto const& uuid    = pack.uuid;
            auto const& version = pack.version;
            auto        path    = mount->embeddedDir / util::utf8ToPath(pack.folder);
            auto        key     = packs::packKey(uuid, version);
            if (packs::manifestKey(path) != key) throw std::runtime_error("Replay pack identity mismatch");
            if (std::ranges::any_of(std::get<0>(active), [&](auto const& p) {
                    return packs::packKey(p.uuid, p.version) == key;
                }))
                continue;
            entries.push_back({uuid, version, util::pathToUtf8(path), static_cast<uint32_t>(entries.size())});
        }
        if (!entries.empty()) {
            mPacksInUse = true;
            auto result = mHost.system().mountResourcePacks(entries);
            if (auto failure = game::errorOf(result)) throw std::runtime_error(failure->reason);
            auto const& mounted = std::get<0>(result);
            if (!mounted.allMounted || !mounted.failures.empty())
                throw std::runtime_error("Incomplete replay pack mount");
        }
        mPackStatus = PackStatus::Loaded;
        return true;
    } catch (std::exception const& ex) {
        if (localFallback) {
            log::warn(mHost.context(), std::string("Skipping cached server packs: ") + ex.what());
            unmount();
            mPackStatus = PackStatus::Skipped;
            return true;
        }
        log::error(mHost.context(), ex.what());
        unmount();
        return reject(error, ex.what());
    }
}

void WorldSync::releasePacks() {
    mArchivePath.clear();
    mArchiveHasPacks = false;
    mDeclaredPacks.clear();
    if (mPacksInUse || !mMountDir.empty()) (void)reloadReplayResourcePacks({});
    else mPackStatus = PackStatus::None;
}

bool WorldSync::clearLaunchConfig(bool required) {
    auto const status = mHost.worldSession().clearReplayLaunchConfig();
    if (auto const* error = game::errorOf(status)) {
        if (!required && !mLaunchConfigRequired && error->code == game::ErrorCode::Unavailable) return true;
        report(status);
        return false;
    }
    mLaunchConfigRequired = false;
    return true;
}

void WorldSync::cancelPendingLaunch() {
    mCancelledLevelId = mLaunch.levelId;
    mAwaitLaunch      = false;
    report(mHost.worldSession().cancelPendingReplayLaunch(mCancelledLevelId));
    requestOrphanSweep();
}

void WorldSync::requestOrphanSweep() {
    mOrphanSweepDone     = false;
    mOrphanSweepAttempts = 0;
    mOrphanSweepRetryAt.reset();
}

void WorldSync::sweepOrphanWorldsIfIdle() {
    if (phase() != Phase::Idle || hasPendingReload() || !canDelete(mHost.clientSession().sessionState())) return;
    auto const time = now();
    if (mOrphanSweepRetryAt && time < *mOrphanSweepRetryAt) return;
    auto const paths = mHost.system().storagePaths();
    if (!game::isOk(paths) || std::get<0>(paths).worldsRoot.empty()) return;
    auto const root      = util::utf8ToPath(std::get<0>(paths).worldsRoot);
    bool       sawBusy   = false;
    bool       sawFailed = false;
    for (auto const& id : findStaleReplayWorldIds(root)) {
        log::info(mHost.context(), "Sweeping stale replay world: " + id);
        auto const result = mHost.worldSession().deleteReplayWorld(id);
        if (auto const* error = game::errorOf(result)) {
            if (error->code == game::ErrorCode::Busy) {
                sawBusy = true;
            } else {
                sawFailed = true;
                report(result);
            }
        }
    }
    if (sawBusy) {
        mOrphanSweepDone    = false;
        mOrphanSweepRetryAt = time + kOrphanSweepBusyRetryInterval;
        return;
    }
    if (sawFailed) {
        ++mOrphanSweepAttempts;
        if (mOrphanSweepAttempts < kOrphanSweepMaxFailedAttempts) {
            mOrphanSweepDone    = false;
            mOrphanSweepRetryAt = time + kOrphanSweepFailedRetryInterval;
            return;
        }
    }
    mOrphanSweepDone     = true;
    mOrphanSweepAttempts = 0;
    mOrphanSweepRetryAt.reset();
}

bool WorldSync::enterReplayWorld(ReplayWorldSpec const& spec, std::string* error) {
    if (error) error->clear();
    if (phase() == Phase::Launching || phase() == Phase::Leaving || phase() == Phase::CleaningUp) {
        return reject(error, "replay world transition already in progress");
    }
    if (!mHost.clientSession().capabilityBits().has(game::CapBit::WorldLaunch)) {
        return reject(error, "replay world launcher not ready");
    }
    auto const paths = mHost.system().storagePaths();
    if (!game::isOk(paths) || std::get<0>(paths).worldsRoot.empty()) {
        return reject(error, "replay worlds directory unavailable");
    }
    auto const session = mHost.clientSession().sessionState();
    if (!outsideWorld(session) && !matchesActive(session)) return reject(error, "Another world is active");
    if (session.localServerBusy && !matchesActive(session)) return reject(error, "local server teardown pending");


    game::LaunchWorldRequest launch{
        .worldName                 = spec.levelName.empty() ? "Playback Replay" : spec.levelName,
        .levelId                   = createReplayWorldId(),
        .initialDimensionId        = spec.initialDimensionId == 0 ? mTargetDimension : spec.initialDimensionId,
        .usePersistentChunks       = mPersistent,
        .spawnX                    = spec.spawnX,
        .spawnY                    = spec.spawnY,
        .spawnZ                    = spec.spawnZ,
        .worldTime                 = static_cast<std::int32_t>(std::clamp<std::int64_t>(
            spec.timeOfDay,
            std::numeric_limits<std::int32_t>::min(),
            std::numeric_limits<std::int32_t>::max()
        )),
        .seed                      = spec.randomSeed,
        .voidGenerator             = spec.useVoidGenerator,
        .networkVersion            = spec.networkVersion,
        .enableServerResourcePacks = !spec.replayFile.empty(),
    };
    auto checked = mConfig.buildReplayWorldSpec(launch, error);
    if (!checked) return false;
    mReturnToStartStartedAt.reset();
    clearReturnToStartTracking(this);
    if (hasJoinedReplayWorld()) {
        mDeleteId = std::move(mLaunch.levelId);
        clearLaunchConfig();
    }
    mLaunch           = std::move(launch);
    mLaunch.worldName = checked->levelName;
    mPreviousGuard   = session.guard;
    mLeavingExisting = !outsideWorld(session);
    mSessionFailed   = false;
    clearFailureOnIdle(this);
    mWorldsRoot      = util::utf8ToPath(std::get<0>(paths).worldsRoot);
    mLaunch.spawnX   = checked->spawnX;
    mTargetSpawnY = mLaunch.spawnY = checked->spawnY;
    mLaunch.spawnZ                 = checked->spawnZ;
    mTargetDimension               = checked->initialDimensionId;
    mBootstrap                     = mTargetDimension != 0;
    mShutdownRequested             = false;
    if (mBootstrap) {
        mLaunch.initialDimensionId = 0;
        auto bounds                = mConfig.resolveHeightBounds(0);
        mLaunch.spawnY             = std::clamp(mLaunch.spawnY, bounds.minY, bounds.maxY - 1);
    }
    if (mArchivePath.empty()) mArchivePath = spec.replayFile;
    setPhase(Phase::Launching);
    resetDimensionTracking();
    if (!mLeavingExisting) return dispatchLaunch(error);
    if (session.inWorld) report(requestLeaveReplayWorld(session.guard));
    return true;
}

bool WorldSync::dispatchLaunch(std::string* error) {
    // Replacing a joined replay may have armed a return while leaving the old world.
    mReturnToStartStartedAt.reset();
    clearReturnToStartTracking(this);
    mLeavingExisting = false;
    mElapsed         = 0.0f;
    mSettled         = 0.0f;
    if (!mDeleteId.empty()) {
        auto const result = mHost.worldSession().deleteReplayWorld(mDeleteId);
        if (!game::isOk(result)) requestOrphanSweep();
        mDeleteId.clear();
    }
    auto const path = mLaunch.enableServerResourcePacks ? mArchivePath : std::filesystem::path{};
    if (!reloadReplayResourcePacks(path, error)) {
        mSessionFailed = true;
        setPhase(Phase::Failed);
        return false;
    }
    auto const packStatus = serverResourcePackStatus();
    bool const probeCache = !path.empty() && packStatus == PackStatus::Skipped && !mResourcePacksInfo.empty()
                         && !mResourcePackStack.empty();
    mLaunch.enableServerResourcePacks = !path.empty() && (packStatus == PackStatus::Loaded || probeCache);
    game::LaunchConfigPayloads payloads{
        .startGame                 = mConfig.startGamePacket(),
        .itemRegistry              = mConfig.itemRegistryPacket(),
        .resourcePacksInfo         = mResourcePacksInfo,
        .resourcePackStack         = mResourcePackStack,
        .enableServerResourcePacks = mLaunch.enableServerResourcePacks,
    };
    bool required = !payloads.itemRegistry.empty()
        || (payloads.enableServerResourcePacks
            && (!payloads.resourcePacksInfo.empty() || !payloads.resourcePackStack.empty()));
    if (!clearLaunchConfig(required)) {
        mSessionFailed = true;
        releasePacks();
        setPhase(Phase::Failed);
        return reject(error, "failed to clear replay launch config");
    }
    mLaunchConfigRequired = required;
    auto configStatus = mHost.worldSession().prepareReplayLaunchConfig(payloads);
    if (auto const* failure = game::errorOf(configStatus);
        probeCache && failure && failure->code == game::ErrorCode::Rejected && failure->primitive == "resourcePackCache") {
        report(configStatus);
        mLaunch.enableServerResourcePacks = payloads.enableServerResourcePacks = false;
        mLaunchConfigRequired = required = !payloads.itemRegistry.empty();
        configStatus = mHost.worldSession().prepareReplayLaunchConfig(payloads);
    }
    if (auto const* failure = game::errorOf(configStatus);
        failure && (required || failure->code != game::ErrorCode::Unavailable)) {
        report(configStatus);
        clearLaunchConfig();
        mSessionFailed = true;
        releasePacks();
        if (probeCache) mPackStatus = PackStatus::Failed;
        setPhase(Phase::Failed);
        return reject(error, failure->reason.empty() ? "replay launch config failed" : failure->reason);
    }
    if (probeCache && payloads.enableServerResourcePacks) mPackStatus = PackStatus::Loaded;
    auto const result = mHost.worldSession().launchReplayWorld(mLaunch);
    if (auto const* failure = game::errorOf(result)) {
        report(result);
        clearLaunchConfig();
        requestOrphanSweep();
        mSessionFailed   = true;
        releasePacks();
        setPhase(Phase::Failed);
        return reject(error, failure->reason.empty() ? "replay world launch failed" : failure->reason);
    }
    mAwaitLaunch = true;


    return true;
}

void WorldSync::startCleanup(game::SessionState const& session) {
    if (!mDeleteId.empty()) requestOrphanSweep();
    mDeleteId = std::move(mLaunch.levelId);
    mLaunch   = {};
    clearCleanupTracking(this);
    setPhase(Phase::CleaningUp);
    if (canDelete(session) && !mDeleteId.empty()) {
        mDeleteDispatched = game::isOk(mHost.worldSession().deleteReplayWorld(mDeleteId));
    }
}

game::Status WorldSync::requestLeaveReplayWorld(game::WorldGuard guard) {
    auto status = mHost.worldSession().leaveReplayWorld(guard);
    if (game::isOk(status) && !mReturnToStartStartedAt) {
        auto const armedAt      = now();
        mReturnToStartStartedAt = armedAt;
        resetReturnToStartTracking(this, armedAt);
    }
    return status;
}

void WorldSync::popToStartMenu(game::SessionState const& session, TimePoint time) {
    mPopAttemptedThisTick = true;
    std::string_view const expected[]{session.screenName};
    if (mHost.clientSession().popTopScreenIfExpected(expected)) mLastPopAt = time;
}

ReturnToStartAction WorldSync::tickReturnToStart(game::SessionState const& session, TimePoint time) {
    using namespace std::chrono;
    if (!mReturnToStartStartedAt) return ReturnToStartAction::Wait;
    bool const   isOutside     = outsideWorld(session);
    bool const   postExitReady = isOutside && session.leaveDone && !session.loadingScreenVisible;
    bool const   menuReady     = postExitReady && isReturnToStartPoppableScreen(session.screenName);
    std::int64_t armedMs{};
    std::int64_t elapsedMs{};
    bool         capExpired{};
    bool         shouldLogState{};
    {
        std::lock_guard lock(returnToStartTrackingMutex());
        auto [it, _] = returnToStartTrackingMap().try_emplace(
            this,
            ReturnToStartTracking{.armedAt = *mReturnToStartStartedAt, .screenName = {}}
        );
        auto& tracking = it->second;
        if (!menuReady) {
            tracking.postExitStartedAt.reset();
        } else if (!tracking.postExitStartedAt) {
            tracking.postExitStartedAt = time;
        }
        armedMs        = duration_cast<milliseconds>(time - tracking.armedAt).count();
        capExpired     = armedMs >= kReturnToStartMaxArmedMs;
        elapsedMs      = capExpired ? kReturnToStartTimeoutMs
                                    : (tracking.postExitStartedAt
                                           ? duration_cast<milliseconds>(time - *tracking.postExitStartedAt).count()
                                           : 0);
        shouldLogState = !tracking.loggedAny || tracking.screenName != session.screenName
                      || tracking.outsideWorld != isOutside || tracking.leaveDone != session.leaveDone
                      || tracking.loadingScreenVisible != session.loadingScreenVisible
                      || tracking.startMenuOnStack != session.startMenuOnStack
                      || tracking.scheduledPopCount != session.scheduledPopCount;
    }
    ReturnToStartInputs inputs{
        .menu                 = menuInputs(session),
        .armed                = true,
        .outsideWorld         = isOutside,
        .leaveDone            = session.leaveDone,
        .loadingScreenVisible = session.loadingScreenVisible,
        .inNonReplayWorld     = inNonReplayWorld(session),
        .canPopToStartMenu    = session.startMenuOnStack && menuReady,
        .elapsedMs            = elapsedMs,
    };
    if (mLastPopAt) inputs.sinceLastPopMs = duration_cast<milliseconds>(time - *mLastPopAt).count();
    auto const action = evaluateReturnToStart(inputs);
    if (action == ReturnToStartAction::Finish) {
        mReturnToStartStartedAt.reset();
        clearReturnToStartTracking(this);
        bool const  isTimeout = capExpired || (!inputs.inNonReplayWorld && !(inputs.outsideWorld && inputs.menu.onStartMenu));
        char const* reason    = inputs.inNonReplayWorld
                                  ? "non_replay_world"
                                  : (inputs.outsideWorld && inputs.menu.onStartMenu ? "start_menu"
                                                                                    : (capExpired ? "cap_timeout" : "timeout"));
        if (isTimeout) {
            log::warn(
                mHost.context(),
                "ReturnToStart Finish reason={} screen={} outside={} leaveDone={} loading={} startOnStack={} popCount={} elapsedMs={} armedMs={}",
                reason,
                session.screenName,
                isOutside,
                session.leaveDone,
                session.loadingScreenVisible,
                session.startMenuOnStack,
                session.scheduledPopCount,
                elapsedMs,
                armedMs
            );
        } else {
            log::info(
                mHost.context(),
                "ReturnToStart Finish reason={} screen={} elapsedMs={} armedMs={}",
                reason,
                session.screenName,
                elapsedMs,
                armedMs
            );
        }
        return action;
    }
    {
        std::lock_guard lock(returnToStartTrackingMutex());
        auto [it, _] = returnToStartTrackingMap().try_emplace(
            this,
            ReturnToStartTracking{.armedAt = *mReturnToStartStartedAt, .screenName = {}}
        );
        auto& tracking = it->second;
        shouldLogState = shouldLogState || tracking.action != action;
        if (shouldLogState) {
            tracking.loggedAny            = true;
            tracking.screenName           = session.screenName;
            tracking.outsideWorld         = isOutside;
            tracking.leaveDone            = session.leaveDone;
            tracking.loadingScreenVisible = session.loadingScreenVisible;
            tracking.startMenuOnStack     = session.startMenuOnStack;
            tracking.scheduledPopCount    = session.scheduledPopCount;
            tracking.action               = action;
        }
    }
    if (action == ReturnToStartAction::PopToStartMenu) {
        log::info(
            mHost.context(),
            "ReturnToStart PopToStartMenu screen={} popCount={} elapsedMs={} armedMs={}",
            session.screenName,
            session.scheduledPopCount,
            elapsedMs,
            armedMs
        );
        popToStartMenu(session, time);
    } else if (shouldLogState && postExitReady && !session.screenName.empty()) {
        log::info(
            mHost.context(),
            "ReturnToStart action={} screen={} outside={} leaveDone={} loading={} startOnStack={} popCount={} elapsedMs={} armedMs={}",
            returnToStartActionName(action),
            session.screenName,
            isOutside,
            session.leaveDone,
            session.loadingScreenVisible,
            session.startMenuOnStack,
            session.scheduledPopCount,
            elapsedMs,
            armedMs
        );
    }
    return action;
}

void WorldSync::leaveReplayWorld() {
    if (phase() == Phase::Leaving || phase() == Phase::CleaningUp) {
        if (!gInFailureLeave) setClearFailureOnIdle(this);
        return;
    }
    auto const session   = mHost.clientSession().sessionState();
    bool const launching = phase() == Phase::Launching;
    bool const joined    = hasJoinedReplayWorld();
    bool const leave     = (joined || (launching && !mLeavingExisting)) && matchesLaunch(session);
    mBootstrap           = false;
    if (leave || (launching && mAwaitLaunch)) {
        if (!gInFailureLeave) setClearFailureOnIdle(this);
        setPhase(Phase::Leaving);
        if (leave) {
            auto status  = requestLeaveReplayWorld(session.guard);
            mAwaitLaunch = false;
            report(status);
        }


    } else if (launching || joined) {
        if (!gInFailureLeave) setClearFailureOnIdle(this);
        if (joined && !inNonReplayWorld(session) && !mReturnToStartStartedAt) {
            auto const armedAt      = now();
            mReturnToStartStartedAt = armedAt;
            resetReturnToStartTracking(this, armedAt);
        }
        startCleanup(session);
    } else {
        if (!gInFailureLeave) mSessionFailed = false;
        setPhase(Phase::Idle);
    }
    mLeavingExisting = false;
    resetDimensionTracking();
    if (phase() == Phase::Idle) {
        clearFailureOnIdle(this);
        clearLaunchConfig();
        releasePacks();
    }
}

void WorldSync::onSessionFailure(std::string_view reason) {
    clearFailureOnIdle(this);
    log::error(mHost.context(), reason);
    mSessionFailed = true;
    ScopedFailureLeave guard;
    leaveReplayWorld();
}

void WorldSync::failLaunch(std::string reason, TickOutcome& outcome) {
    clearFailureOnIdle(this);
    outcome.launchFailed  = true;
    outcome.failureReason = std::move(reason);
    log::warn(mHost.context(), outcome.failureReason);
    mSessionFailed = true;
    ScopedFailureLeave guard;
    leaveReplayWorld();
}

void WorldSync::finishCleanup(bool deferred, TickOutcome& outcome) {
    if (deferred) {
        log::warn(mHost.context(), "Replay cleanup timed out; deferring to orphan sweep");
        requestOrphanSweep();
    }
    if (takeClearFailureOnIdle(this)) mSessionFailed = false;
    clearAckFallbackReady(this);
    clearCleanupTracking(this);
    clearLaunchConfig();
    releasePacks();
    mDeleteId.clear();
    mLaunch                     = {};
    outcome.justFinishedCleanup = true;
    if (mReload) mCleanupFinishedAt = now();
    setPhase(Phase::Idle);
}

WorldSync::TickOutcome WorldSync::tickWorldLifecycle(float dtSeconds) {
    TickOutcome outcome;
    float const dt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, kMaxTickDtSec) : 0.0f;
    mPopAttemptedThisTick = false;
    // The native menu can settle after cleanup has already reached Idle.
    if (mReturnToStartStartedAt) tickReturnToStart(mHost.clientSession().sessionState(), now());
    // Native entry can race cancellation even after cleanup has returned to Idle.
    auto leaveLateArrival = [this](game::SessionState const& late) {
        if (!late.inWorld || late.inServer || !late.guard.sessionId || late.levelId != mCancelledLevelId) return;
        auto const status = requestLeaveReplayWorld(late.guard);
        if (game::isOk(status)) mCancelledLevelId.clear();
        else report(status);
        requestOrphanSweep();
    };
    if (!mCancelledLevelId.empty() && phase() == Phase::Idle) {
        leaveLateArrival(mHost.clientSession().sessionState());
    }
    if (auto pending = peekPendingSimulationMode(this); pending && phase() != Phase::Failed) {
        setSimulationMode(*pending);
    }
    if (phase() == Phase::Idle) {
        if (!mOrphanSweepDone) sweepOrphanWorldsIfIdle();
        if (mReload && mCleanupFinishedAt
            && now() - *mCleanupFinishedAt >= std::chrono::milliseconds(kPendingReloadTimeoutMs)) {
            log::error(mHost.context(), "Pending replay reload timed out");
            mReload.reset();
        }
        return outcome;
    }
    if (phase() == Phase::Failed) return outcome;
    auto session = mHost.clientSession().sessionState();
    if (!mCancelledLevelId.empty()) leaveLateArrival(session);
    float const previousElapsed = mElapsed;
    mElapsed += dt;
    if (phase() == Phase::Launching && mLeavingExisting) {
        mSettled = canDelete(session) ? mSettled + dt : 0.0f;
        if (mSettled >= kLeaveSettleSec) {
            outcome.launchFailed = !dispatchLaunch(&outcome.failureReason);
        } else if (mElapsed >= kLeaveTimeoutSec) {
            failLaunch("timed out leaving existing world", outcome);
        }
    } else if (phase() == Phase::Launching) {
        if (session.inWorld && !session.levelId.empty() && !matchesLaunch(session)) {
            mReload.reset();
            failLaunch("Replay cancelled: entered another world: " + session.levelId, outcome);
            if (mAwaitLaunch) cancelPendingLaunch();
            finishCleanup(false, outcome);
            return outcome;
        }
        auto launch = mHost.worldSession().launchStatus();
        if (auto failure = game::errorOf(launch)) {
            if (failure->code != game::ErrorCode::Busy || mElapsed >= kLaunchTimeoutSec)
                failLaunch(failure->reason, outcome);
            return outcome;
        }
        auto const& status  = std::get<0>(launch);
        bool const  current = status.levelId == mLaunch.levelId;

        bool const matches = current && matchesLaunch(session);
        if (current && status.progress == game::NativeProgress::Failed) {
            mAwaitLaunch = false;
            failLaunch(status.error.empty() ? "unknown error" : status.error, outcome);
            return outcome;
        }
        mSettled = matches && session.worldReady && session.playerAvailable
                        && session.guard.dimensionId == mLaunch.initialDimensionId
                        && status.progress == game::NativeProgress::Ready
                     ? mSettled + dt
                     : 0.f;
        if (mSettled >= kLaunchSettleSec) {
            mAwaitLaunch = false;
            mJoinedGuard = session.guard;
            bool warnedVanillaHeight = false;
            for (auto const& profile : mConfig.dimensionDefinitionPlan()) {
                if (profile.dimensionId < protocol::kFirstCustomDimensionId) {
                    auto const defaults = protocol::WorldConfigurationStore{}.resolveHeightBounds(profile.dimensionId);
                    if (!warnedVanillaHeight && !defaults.degraded
                        && (profile.bounds.minY != defaults.minY || profile.bounds.maxY != defaults.maxY)) {
                        log::warn(mHost.context(), "Replay cannot override vanilla dimension heights; using native bounds");
                        warnedVanillaHeight = true;
                    }
                    continue;
                }
                auto result = mHost.worldSession().installDimensionDefinition(session.guard, profile);
                if (game::isOk(result))
                    result = mHost.worldSession().registerDimension(session.guard, profile);
                if (auto failure = game::errorOf(result)) {
                    failLaunch(failure->reason, outcome);
                    return outcome;
                }
            }
            setPhase(Phase::Active);
            if (mBootstrap) {
                LivePoseSample pose{float(mLaunch.spawnX), float(mTargetSpawnY), float(mLaunch.spawnZ)};
                pose.hasPosition = true;
                if (ensureDimension(mTargetDimension, pose) == DimensionEnsureOutcome::Failed)
                    failLaunch("Initial dimension change failed", outcome);
            } else outcome.justEnteredReplayWorld = true;


        } else if (mElapsed >= kLaunchTimeoutSec) {
            failLaunch("timed out launching replay world", outcome);
        }
    } else if (phase() == Phase::Active) {
        if (!isDimensionTransitionPending() && !matchesActive(session)) leaveReplayWorld();
        else {
            outcome.dimension = pollDimensionTransition();
            if (mBootstrap && outcome.dimension == DimensionPollOutcome::Completed) {
                mBootstrap                     = false;
                outcome.justEnteredReplayWorld = true;
            } else if (outcome.dimension == DimensionPollOutcome::Failed)
                failLaunch("Replay dimension change failed", outcome);
        }
    } else if (phase() == Phase::Leaving) {
        auto const timeout = mShutdownRequested ? kShutdownLaunchCancelTimeoutSec : kAwaitLaunchCancelTimeoutSec;
        if (mAwaitLaunch) {
            if (matchesLaunch(session)) {
                auto status  = requestLeaveReplayWorld(session.guard);
                mAwaitLaunch = false;
                report(status);
            } else if (mElapsed >= timeout) {
                log::warn(mHost.context(), "Timed out waiting for cancelled replay launch: " + mLaunch.levelId);
                cancelPendingLaunch();
                session = mHost.clientSession().sessionState();
                leaveLateArrival(session);
            } else {
                auto result = mHost.worldSession().launchStatus();
                auto status = std::get_if<game::LaunchStatus>(&result);
                if (status && status->levelId == mLaunch.levelId && status->progress == game::NativeProgress::Failed)
                    mAwaitLaunch = false;
            }
        }
        if (!mAwaitLaunch) {
            if (canDelete(session)) startCleanup(session);
            else if (mElapsed >= kLeaveHardTimeoutSec) {
                log::warn(
                    mHost.context(),
                    "Replay leave timed out; retaining teardown ownership while waiting for native exit "
                    "id={} inWorld={} inServer={} localServerBusy={} leaveDone={}",
                    mLaunch.levelId,
                    session.inWorld,
                    session.inServer,
                    session.localServerBusy,
                    session.leaveDone
                );
                clearLaunchConfig();
                releasePacks();
                startCleanup(session);
            } else if (mElapsed >= kLeaveTimeoutSec && previousElapsed < kLeaveTimeoutSec && matchesLaunch(session))
                report(requestLeaveReplayWorld(session.guard));
        }


    } else if (phase() == Phase::CleaningUp) {
        auto removeDirFallback = [&] {
            // Only a canonical generated directory is eligible for raw filesystem removal.
            if (mWorldsRoot.empty() || !isReplayWorldId(mDeleteId)) return;
            auto const      target = mWorldsRoot / util::utf8ToPath(mDeleteId);
            std::error_code ec;
            std::filesystem::remove_all(target, ec);
            std::error_code existsEc;
            if (ec || std::filesystem::exists(target, existsEc) || existsEc) requestOrphanSweep();
        };
        auto&      tracking          = cleanupTrackingForTick(this);
        bool const idleForDelete     = canDelete(session);
        bool       deleteUnavailable = false;
        bool       deleteBusy        = false;
        if (idleForDelete && !mDeleteDispatched && !mDeleteId.empty() && mElapsed >= tracking.nextDeleteAttemptAt
            && tracking.failedAttempts < kMaxDeleteFailedAttempts) {
            auto const status = mHost.worldSession().deleteReplayWorld(mDeleteId);
            if (game::isOk(status)) {
                mDeleteDispatched       = true;
                tracking.lastState      = CleanupDeleteState::None;
                tracking.failedAttempts = 0;
                tracking.lastError.clear();
            } else if (auto const* err = game::errorOf(status)) {
                if (err->code == game::ErrorCode::Unavailable) {
                    deleteUnavailable  = true;
                    tracking.lastState = CleanupDeleteState::Unavailable;
                    tracking.lastError = err->reason;
                } else if (err->code == game::ErrorCode::Busy) {
                    deleteBusy = true;
                    bool const isActiveGuard = err->reason.starts_with("Server active")
                                            || err->reason.starts_with("World active or leave pending");
                    tracking.lastState =
                        isActiveGuard ? CleanupDeleteState::ActiveGuard : CleanupDeleteState::Pending;
                    if (tracking.lastError != err->reason || mElapsed >= tracking.nextLogAt) {
                        tracking.lastError = err->reason;
                        tracking.nextLogAt = mElapsed + kCleanupWaitLogIntervalSec;
                        report(status);
                    }
                } else {
                    ++tracking.failedAttempts;
                    tracking.lastState           = CleanupDeleteState::Failed;
                    tracking.nextDeleteAttemptAt = mElapsed + kDeleteFailedBackoffSec;
                    if (tracking.lastError != err->reason || mElapsed >= tracking.nextLogAt) {
                        tracking.lastError = err->reason;
                        tracking.nextLogAt = mElapsed + kCleanupWaitLogIntervalSec;
                        report(status);
                    }
                }
            }
        } else if (idleForDelete && !mDeleteDispatched && !mDeleteId.empty()) {
            deleteBusy = tracking.lastState == CleanupDeleteState::Pending
                      || tracking.lastState == CleanupDeleteState::ActiveGuard;
        }
        bool deletedOnDisk = false;
        if (idleForDelete && mDeleteDispatched && !mWorldsRoot.empty() && isReplayWorldId(mDeleteId)) {
            std::error_code rootEc;
            if (std::filesystem::exists(mWorldsRoot, rootEc) && !rootEc) {
                std::error_code ec;
                deletedOnDisk = !std::filesystem::exists(mWorldsRoot / util::utf8ToPath(mDeleteId), ec) && !ec;
            }
        }
        mSettled = idleForDelete && (mDeleteDispatched || mDeleteId.empty()) ? mSettled + dt : 0.0f;
        if (deletedOnDisk) {
            finishCleanup(false, outcome);
        } else if (deleteUnavailable && idleForDelete) {
            removeDirFallback();
            finishCleanup(false, outcome);
        } else if (mSettled >= kDeleteGraceSec) {
            if (!mWorldsRoot.empty() && isReplayWorldId(mDeleteId)) {
                std::error_code rootEc;
                if (std::filesystem::exists(mWorldsRoot, rootEc) && !rootEc) {
                    std::error_code existsEc;
                    if (std::filesystem::exists(mWorldsRoot / util::utf8ToPath(mDeleteId), existsEc) || existsEc) {
                        requestOrphanSweep();
                    }
                }
            }
            finishCleanup(false, outcome);
        } else if (idleForDelete && tracking.lastState == CleanupDeleteState::Failed
                   && tracking.failedAttempts >= kMaxDeleteFailedAttempts) {
            // Bounded retries exhausted while verified idle: defer to orphan sweep without raw remove_all.
            log::warn(
                mHost.context(),
                "Replay cleanup exhausted failed delete retries; deferring to orphan sweep id={} reason={}",
                mDeleteId,
                tracking.lastError
            );
            finishCleanup(true, outcome);
        } else if (mElapsed >= kDeleteTimeoutSec) {
            if (!idleForDelete) {
                if (!tracking.loggedTimeout || mElapsed >= tracking.nextLogAt) {
                    tracking.loggedTimeout = true;
                    tracking.nextLogAt     = mElapsed + kCleanupWaitLogIntervalSec;
                    log::warn(
                        mHost.context(),
                        "Replay cleanup waiting for native teardown id={} inWorld={} inServer={} localServerBusy={} leaveDone={}",
                        mDeleteId,
                        session.inWorld,
                        session.inServer,
                        session.localServerBusy,
                        session.leaveDone
                    );
                }
            } else if (deleteBusy || tracking.lastState == CleanupDeleteState::Pending
                       || tracking.lastState == CleanupDeleteState::ActiveGuard) {
                if (!tracking.loggedTimeout || mElapsed >= tracking.nextLogAt) {
                    tracking.loggedTimeout = true;
                    tracking.nextLogAt     = mElapsed + kCleanupWaitLogIntervalSec;
                    log::warn(
                        mHost.context(),
                        "Replay cleanup retaining ownership while native delete is busy id={} reason={}",
                        mDeleteId,
                        tracking.lastError
                    );
                }
            } else if (tracking.lastState == CleanupDeleteState::Failed) {
                if (!tracking.loggedTimeout || mElapsed >= tracking.nextLogAt) {
                    tracking.loggedTimeout = true;
                    tracking.nextLogAt     = mElapsed + kCleanupWaitLogIntervalSec;
                    log::warn(
                        mHost.context(),
                        "Replay cleanup retrying failed native delete id={} attempt={}/{} reason={}",
                        mDeleteId,
                        tracking.failedAttempts,
                        kMaxDeleteFailedAttempts,
                        tracking.lastError
                    );
                }
            } else if (mDeleteDispatched) {
                if (!tracking.loggedTimeout || mElapsed >= tracking.nextLogAt) {
                    tracking.loggedTimeout = true;
                    tracking.nextLogAt     = mElapsed + kCleanupWaitLogIntervalSec;
                    log::warn(
                        mHost.context(),
                        "Replay cleanup retaining ownership while delete settles id={}",
                        mDeleteId
                    );
                }
            } else if (!tracking.loggedTimeout || mElapsed >= tracking.nextLogAt) {
                tracking.loggedTimeout = true;
                tracking.nextLogAt     = mElapsed + kCleanupWaitLogIntervalSec;
                log::warn(
                    mHost.context(),
                    "Replay cleanup retaining ownership before delete dispatch id={}",
                    mDeleteId
                );
            }
        }
    }
    return outcome;
}

bool WorldSync::hasPendingReload() const noexcept { return mReload.has_value(); }

bool WorldSync::schedulePendingReload(std::filesystem::path const& filePath, int restoreTick, std::string* error) {
    if (filePath.empty()) return reject(error, "Cannot schedule pending reload: replay file path is empty");
    mReload = PendingReload{filePath, std::max(0, restoreTick)};
    mCleanupFinishedAt.reset();
    if (phase() == Phase::Idle) mCleanupFinishedAt = now();
    if (error) error->clear();
    return true;
}

std::optional<WorldSync::PendingReload>
WorldSync::takePendingReload(std::optional<PendingReloadInputs> menu, PendingReloadAction* action) {
    using namespace std::chrono;
    if (action) *action = PendingReloadAction::Wait;
    if (!mReload || phase() != Phase::Idle) return std::nullopt;
    auto const time = now();
    if (!mCleanupFinishedAt) mCleanupFinishedAt = time;
    auto const session = mHost.clientSession().sessionState();
    auto inputs = menu.value_or(menuInputs(session));
    inputs.showingBlockingScreen = inputs.showingBlockingScreen || session.loadingScreenVisible || !canDelete(session);
    inputs.popRateLimited = inputs.popRateLimited || mPopAttemptedThisTick
                         || (mLastPopAt && time - *mLastPopAt < milliseconds(kPendingReloadPopCooldownMs));
    inputs.elapsedMs    = duration_cast<milliseconds>(time - *mCleanupFinishedAt).count();
    auto const decision = evaluatePendingReload(inputs);
    if (decision == PendingReloadAction::PopToStartMenu) {
        if (session.scheduledPopCount != 0 || session.onStartMenu) return std::nullopt;
        if (playback::core::replay::isReturnToStartPoppableScreen(session.screenName)) {
            // Consume the request here so only a successful native pop starts the shared cooldown.
            popToStartMenu(session, time);
        } else if (menu && action && session.screenName.empty()) {
            // A host with its own stack gates can still handle an unnamed screen.
            mPopAttemptedThisTick = true;
            *action = decision;
        }
        return std::nullopt;
    }
    if (action) *action = decision;
    if (decision == PendingReloadAction::StartReplay) return std::exchange(mReload, std::nullopt);
    if (decision == PendingReloadAction::AbortTimeout) {
        log::error(mHost.context(), "Pending replay reload timed out");
        mReload.reset();
    }
    return std::nullopt;
}

WorldSync::TimePoint WorldSync::now() const { return mNowForTest.value_or(Clock::now()); }

void WorldSync::setNowForTest(std::optional<TimePoint> time) noexcept { mNowForTest = time; }

bool WorldSync::isDimensionTransitionPending() const noexcept { return mTracker.isPending(); }

bool WorldSync::dimensionTransitionFailed() const noexcept { return mDimensionFailed.load(); }

void WorldSync::clearDispatch() {
    mDispatchGuard = {};

    mLastAckAttempt.reset();
}

void WorldSync::cancelTransition(bool superseded) {


    if (superseded) {
        mTracker.supersede();
        mTracker.mutablePendingSnapshotApply().reset();
    } else {
        mTracker.cancelActive();
    }
    clearDispatch();
}

void WorldSync::resetDimensionTracking() {
    cancelTransition(false);
    mTracker.reset();
    mDimensionFailed = false;
    publishReplayIsolation();
}

void WorldSync::failTransition(std::string_view reason) {
    log::error(mHost.context(), reason);
    cancelTransition(false);
    mDimensionFailed = true;
    publishReplayIsolation();
}

WorldSync::DimensionEnsureOutcome WorldSync::ensureDimension(
    std::int32_t                  targetDimensionId,
    std::optional<LivePoseSample> pose,
    TimePoint                     time,
    bool                          relocateWithinDimension,
    std::function<bool()>         beforeDispatch
) {
    if (targetDimensionId < 0) return DimensionEnsureOutcome::Ready;
    auto const session = mHost.clientSession().sessionState();
    if (isDimensionTransitionPending()) {
        if (!relocateWithinDimension && mTracker.pendingDimensionId() == targetDimensionId) {
            return DimensionEnsureOutcome::Pending;
        }
        failTransition("Overlapping dimension changes");
        return DimensionEnsureOutcome::Failed;
    } else if (!relocateWithinDimension && session.playerAvailable && session.guard.dimensionId == targetDimensionId) {
        return DimensionEnsureOutcome::Ready;
    }
    if (!matchesActive(session) || mConfig.resolveHeightBounds(targetDimensionId).degraded
        || !mHost.clientSession().capabilityBits().has(game::CapBit::DimensionChange)
        || (beforeDispatch && !beforeDispatch())) {
        failTransition("Dimension teleport preparation failed");
        return DimensionEnsureOutcome::Failed;
    }
    game::DimensionChangeRequest change{
        targetDimensionId,
        {0.0f, 70.0f, 0.0f}
    };
    if (pose && pose->positionValid()) change.spawnPos = {pose->x, pose->y, pose->z};

    clearAckFallbackReady(this);
    mTracker.beginTransition(targetDimensionId, {}, mNowForTest.value_or(time));
    mDispatchGuard = session.guard;
    publishReplayIsolation();
    auto const result = mHost.worldSession().changeDimension(session.guard, change);
    if (auto const* error = game::errorOf(result)) {
        failTransition(error->reason.empty() ? "Dimension teleport failed" : error->reason);
        return DimensionEnsureOutcome::Failed;
    }


    return DimensionEnsureOutcome::Pending;
}

WorldSync::DimensionPollOutcome WorldSync::pollDimensionTransition(TimePoint time) {
    if (!isDimensionTransitionPending()) return DimensionPollOutcome::Idle;
    time               = mNowForTest.value_or(time);
    auto const elapsed = time - mTracker.startedAt();
    auto const request = mTracker.request();
    auto const target  = *mTracker.pendingDimensionId();
    auto       result  = mHost.worldSession().dimensionStatus();
    auto const session = mHost.clientSession().sessionState();
    // A completed transfer can rotate the session epoch. Its status still names the source.
    if (!matchesLaunch(session) || session.guard.generation != mDispatchGuard.generation
        || (session.guard.sessionId != mDispatchGuard.sessionId && session.guard.dimensionId != target)) {
        failTransition("Dimension teleport session expired");
        return DimensionPollOutcome::Failed;
    }
    if (elapsed >= 30s) {
        failTransition("Dimension transition timeout");
        return DimensionPollOutcome::Failed;
    }
    if (auto failure = game::errorOf(result)) {
        if (failure->code == game::ErrorCode::Busy) return DimensionPollOutcome::Pending;
        failTransition(failure->reason);
        return DimensionPollOutcome::Failed;
    }
    auto const& status = std::get<0>(result);
    if (status.sessionId != mDispatchGuard.sessionId || status.targetDimensionId != target) {
        mTracker.setSettledUpdates(0);
        return DimensionPollOutcome::Pending;
    }
    if (status.progress == game::NativeProgress::Failed) {
        failTransition(status.error.empty() ? "Dimension teleport failed" : status.error);
        return DimensionPollOutcome::Failed;
    }
    bool const waiting = session.waitingForDimensionAck || status.waitingForAck;
    bool const arrived = session.playerAvailable && session.guard.dimensionId == target;
    bool const ackFallbackQueuedBeforePoll =
        request->acknowledgmentFallbackQueued.load(std::memory_order_acquire);
    // A provider can keep completion pending until the loading screen and ACK gates clear.
    if (arrived && waiting && !ackFallbackQueuedBeforePoll && elapsed >= 1s
        && (!mLastAckAttempt || time - *mLastAckAttempt >= 1s)) {
        mLastAckAttempt = time;
        if (game::isOk(mHost.worldSession().retryDimensionChangeAck(session.guard))) {
            request->acknowledgmentFallbackQueued = true;
        }
    }
    if (status.progress == game::NativeProgress::Ready) request->status = DimensionTransitionStatus::Succeeded;
    bool const dispatched = request->status.load() == DimensionTransitionStatus::Succeeded;
    bool const acknowledgmentGraceComplete = !waiting || ackFallbackQueuedBeforePoll;
    bool const worldReady =
        session.worldReady
        || (ackFallbackQueuedBeforePoll && status.progress == game::NativeProgress::Ready
            && session.inWorld && session.playerAvailable && session.clientAvailable
            && session.readyToRender && !session.loadingScreenVisible
            && session.guard.sessionId != 0 && session.guard.dimensionId >= 0);
    if (!arrived || !dispatched || !session.clientAvailable || !acknowledgmentGraceComplete || !worldReady
        || session.loadingScreenVisible) {
        mTracker.setSettledUpdates(0);
        return DimensionPollOutcome::Pending;
    }
    if (waiting && mTracker.settledUpdates() == 0) {
        log::warn(
            mHost.context(),
            "Replay dimension transition generation " + std::to_string(request->generation) + " reached dimension "
                + std::to_string(target)
                + " but its client acknowledgment remains pending; continuing after the fallback grace period"
        );
    }
    mTracker.setSettledUpdates(mTracker.settledUpdates() + 1);
    if (mTracker.settledUpdates() < 2) return DimensionPollOutcome::Pending;
    mJoinedGuard = session.guard;
    if (ackFallbackQueuedBeforePoll && !session.worldReady && session.guard.sessionId != 0
        && session.guard.dimensionId >= 0) {
        setAckFallbackReady(this, session.guard.sessionId, session.guard.dimensionId);
    } else {
        clearAckFallbackReady(this);
    }
    mTracker.noteCompleted(request->generation);
    clearDispatch();
    publishReplayIsolation();
    return DimensionPollOutcome::Completed;
}

void WorldSync::reset() {
    clearAckFallbackReady(this);
    if (phase() != Phase::Idle && phase() != Phase::Failed) {
        // Replayer::shutdown resets the lifecycle even if stopOwned already requested a leave.
        mShutdownRequested = true;
        mReload.reset();
        clearLaunchConfig();
        leaveReplayWorld();
        return;
    }
    mConfig.reset();
    mResourcePacksInfo.clear();
    mResourcePackStack.clear();
    clearLaunchConfig();
    mTargetDimension = 0;
    mBootstrap = mPersistent = mAwaitLaunch = false;
    mLaunch                                 = {};
    mPreviousGuard                          = {};
    mJoinedGuard                            = {};
    mLeavingExisting                        = false;
    requestOrphanSweep();
    mSessionFailed                          = false;
    clearFailureOnIdle(this);
    mDeleteId.clear();
    mWorldsRoot.clear();
    mReload.reset();
    mCleanupFinishedAt.reset();
    mLastPopAt.reset();
    mReturnToStartStartedAt.reset();
    clearReturnToStartTracking(this);
    clearCleanupTracking(this);
    mPopAttemptedThisTick = false;
    clearPendingSimulationMode(this);
    setPhase(Phase::Idle);
    resetDimensionTracking();
    releasePacks();
}

} // namespace playback::core::replay
