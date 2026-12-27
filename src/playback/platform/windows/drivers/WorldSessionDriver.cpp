#include "WorldInternal.h"
#include "playback/game/caps/SessionCap.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/gui/screens/models/MinecraftScreenModel.h"
#include "mc/world/level/DaylightCycle.h"
#include "mc/world/level/LevelSeed64.h"
#include "mc/world/level/LevelSettings.h"
#include "mc/world/level/dimension/DimensionDefinitionGroup.h"
#include "mc/world/level/storage/GameRuleId.h"
#include "mc/world/level/storage/GameRules.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/ILevelListCache.h"
#include "mc/world/level/storage/LevelData.h"
#include <algorithm>
#include <chrono>
#include <string>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include "mc/network/packet/DimensionDataPacket.h"
#include "mc/network/packet/ResourcePackStackPacket.h"
#include "mc/network/packet/ResourcePacksInfoPacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/DimensionManager.h"
#include "mc/world/level/GeneratorType.h"
#include "playback/platform/windows/abi/WorldAbiCompat.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/network/PacketSender.h"
#include "mc/network/packet/PlayerActionPacket.h"
#include "mc/network/packet/PlayerActionType.h"
#include "mc/server/commands/CommandPermissionLevel.h"
#include "mc/server/commands/PlayerPermissionLevel.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/level/BlockPos.h"

namespace playback::game::world {
using namespace native;
using namespace internal;

namespace internal {
Status clearReplayLaunchConfig(Context& c) try {
    if (!c.onOwner()) return wrongThread(__func__);
    auto& launch = c.replayLaunch;
    {
        std::lock_guard lock(launch.mutex);
        ++launch.generation;
        launch.packPackets.store(nullptr, std::memory_order_release);
        launch.active               = false;
        launch.serverPacksEnabled   = false;
        launch.customBlocksApplied  = false;
        launch.recordedItemRegistry = false;
        launch.startGame.reset();
        launch.startGameBytes.clear();
        launch.itemRegistryBytes.clear();
        launch.resourcePacksInfoBytes.clear();
        launch.resourcePackStackBytes.clear();
    }
    // The repository helper owns cachedPackKeys and retains them if removal needs a retry.
    return removeCachedResourcePacks(c);
} catch (...) {
    return failed(__func__);
}

Status prepareReplayLaunchConfig(Context& c, LaunchConfigPayloads const& payloads) try {
    if (!c.onOwner()) return wrongThread(__func__);
    auto cleared = internal::clearReplayLaunchConfig(c);
    if (!isOk(cleared)) return cleared;

    auto bytes = payloads;
    std::shared_ptr<::StartGamePacket const> start;
    if (!bytes.startGame.empty()) {
        start = std::static_pointer_cast<::StartGamePacket>(decode(MinecraftPacketIds::StartGame, bytes.startGame));
        if (!start) return invalid(__func__);
    }
    std::shared_ptr<ReplayPackPackets const> packs;
    if (bytes.enableServerResourcePacks && !bytes.resourcePacksInfo.empty()) {
        auto info = std::static_pointer_cast<::ResourcePacksInfoPacket>(
            decode(MinecraftPacketIds::ResourcePacksInfo, bytes.resourcePacksInfo)
        );
        if (!info) return invalid(__func__);
        if (!bytes.resourcePackStack.empty()) {
            auto stack = std::static_pointer_cast<::ResourcePackStackPacket>(
                decode(MinecraftPacketIds::ResourcePackStack, bytes.resourcePackStack)
            );
            if (!stack) return invalid(__func__);
            packs = std::make_shared<ReplayPackPackets const>(ReplayPackPackets{info, std::move(stack)});
        }
        auto loaded = loadCachedResourcePacks(c, *info);
        if (!isOk(loaded)) {
            auto rollback = internal::clearReplayLaunchConfig(c);
            return isOk(rollback) ? loaded : rollback;
        }
    }

    auto& launch = c.replayLaunch;
    std::lock_guard lock(launch.mutex);
    ++launch.generation;
    launch.startGame              = std::move(start);
    launch.startGameBytes         = std::move(bytes.startGame);
    launch.serverPacksEnabled     = bytes.enableServerResourcePacks;
    launch.resourcePacksInfoBytes = std::move(bytes.resourcePacksInfo);
    launch.resourcePackStackBytes = std::move(bytes.resourcePackStack);
    // ItemRegistryPacket::read requires the login thread's live registry.
    launch.itemRegistryBytes      = std::move(bytes.itemRegistry);
    launch.recordedItemRegistry   = !launch.itemRegistryBytes.empty();
    launch.active                 = true;
    launch.packPackets.store(std::move(packs), std::memory_order_release);
    return okStatus();
} catch (...) {
    auto rollback = internal::clearReplayLaunchConfig(c);
    if (!isOk(rollback)) return rollback;
    return failed(__func__);
}
} // namespace internal

namespace {
using core::replay::RecordedDimensionHeightRange;
using game::compat::dimensionIdValue;
using game::compat::makeDimensionType;

// Older headers expose an empty name store. Keep the legacy layout confined to
// those stubs; a new, nonempty SDK layout must provide its own typed access.
struct DimensionIdTypeHash {
    size_t operator()(DimensionIdType const& id) const noexcept { return static_cast<size_t>(dimensionIdValue(id)); }
};

struct DimensionBidirectionalMapLayout {
    std::unordered_map<std::string, DimensionIdType>                      mRight;
    std::unordered_map<DimensionIdType, std::string, DimensionIdTypeHash> mLeft;
};
static_assert(sizeof(DimensionBidirectionalMapLayout) == 128 && alignof(DimensionBidirectionalMapLayout) == 8);

struct DimensionNameIdStoreLayout {
    DimensionIdType                 mFirstCustomId;
    DimensionIdType                 mMaxId;
    DimensionIdType                 mNextCustomId;
    DimensionBidirectionalMapLayout mNameIdMap;
    DimensionBidirectionalMapLayout mUnclaimedNameIdMap;
};

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W"                                                                                  \
                                 "invalid-"                                                                            \
                                 "offsetof"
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
        static_assert(std::is_empty_v<Store>);
        if (reinterpret_cast<std::uintptr_t>(rawStore) % alignof(DimensionNameIdStoreLayout) != 0)
            return static_cast<DimensionNameIdStoreLayout*>(nullptr);
        return reinterpret_cast<DimensionNameIdStoreLayout*>(rawStore);
    }
}

template <typename Def>
[[nodiscard]] std::optional<RecordedDimensionHeightRange>
extractDimensionDefinitionHeightRange(Def const& def) noexcept {
    int32_t minimum{};
    int64_t maximum{};
    if constexpr (requires {
                      def.mMinY;
                      def.mHeightRange;
                  }) {
        if (def.mHeightRange <= 0) return std::nullopt;
        minimum = def.mMinY;
        maximum = static_cast<int64_t>(def.mMinY) + static_cast<int64_t>(def.mHeightRange);
    } else {
        minimum = def.mHeightMinimum;
        maximum = static_cast<int64_t>(def.mHeightMaximum);
    }
    if (!std::in_range<int32_t>(maximum)) return std::nullopt;
    auto const end = static_cast<int32_t>(maximum);
    if (!core::replay::isValidRecordedHeightRange(minimum, end)) return std::nullopt;
    return RecordedDimensionHeightRange{minimum, end};
}

template <typename Def>
void applyDimensionDefinitionFields(Def& def, DimensionProfile const& custom, Def const* src = nullptr) {
    if constexpr (requires {
                      def.mMinY;
                      def.mHeightRange;
                  }) {
        def.mMinY        = custom.bounds.minY;
        def.mHeightRange = custom.bounds.maxY - custom.bounds.minY;
    } else {
        def.mHeightMinimum = custom.bounds.minY;
        def.mHeightMaximum = custom.bounds.maxY;
    }
    if constexpr (requires { def.mCloudHeight; }) {
        if (src) def.mCloudHeight = src->mCloudHeight;
        else def.mCloudHeight = 128;
    }
    if constexpr (requires { def.mRenderClouds; }) {
        if (src) def.mRenderClouds = src->mRenderClouds;
    }
    if constexpr (requires { def.mPackId; }) {
        if (src) def.mPackId = src->mPackId;
    }
    if constexpr (requires { def.mDefaultBiome; }) {
        if (src) def.mDefaultBiome = src->mDefaultBiome;
        if (def.mDefaultBiome->empty()) def.mDefaultBiome = std::string{"minecraft:ocean"};
    }
    def.mGeneratorType = static_cast<GeneratorType>(custom.generatorType);
    if constexpr (requires { def.mDimensionType; }) def.mDimensionType = makeDimensionType(custom.dimensionId);
}

template <typename Manager>
[[nodiscard]] auto* dimensionDefinitionMap(Manager& mgr) noexcept {
    if constexpr (requires { mgr.mDimensionDefinitionGroup->mDimensionDefinitions.get(); }) {
        return &mgr.mDimensionDefinitionGroup->mDimensionDefinitions.get();
    } else if constexpr (requires { mgr.mDimensionDefinitions.get().has_value(); }) {
        auto& group = mgr.mDimensionDefinitions.get();
        return group ? &group->mDimensionDefinitions.get() : nullptr;
    } else {
        return &mgr.mDimensionDefinitions->mDimensionDefinitions.get();
    }
}
} // namespace

namespace {
namespace session {
Result<bool> isWorldReady(Context& c, WorldGuard g) {
    WORLD_GUARD();
    return client::sessionState(c).worldReady;
}

Result<DimensionProfile> readDimensionProfile(Context& c, WorldGuard g) {
    WORLD_GUARD();
    auto& dim = local()->getDimension();
    auto  lo = int32_t(dim.mHeightRange->mMin), hi = int32_t(dim.mHeightRange->mMax);
    if (!core::protocol::DimensionHeightBounds::validRange(lo, hi)) return unavailable(__func__);
    DimensionProfile result{
        g.dimensionId,
        *dim.mName,
        {lo, hi, g.dimensionId >= kFirstCustomDimensionId, false}
    };
    if (auto* defs = dimensionDefinitionMap(local()->getLevel().getDimensionManager())) {
        if (auto it = defs->find(result.name); it != defs->end())
            result.generatorType = static_cast<int>(static_cast<GeneratorType>(it->second.mGeneratorType));
    }
    return result;
}
Result<std::optional<std::string>> readDimensionDefinitions(Context& c, WorldGuard g) try {
    WORLD_GUARD();
    auto p = MinecraftPackets::createPacket(MinecraftPacketIds::DimensionDataPacket);
    if (!p) return unavailable(__func__);
    auto& defs = static_cast<DimensionDataPacket&>(*p).mDimensionDefinitionGroup->mDimensionDefinitions.get();
    if (auto* srcDefs = dimensionDefinitionMap(local()->getLevel().getDimensionManager())) {
        for (auto& [key, d] : *srcDefs) {
            if ([](auto const& def) {
                    if constexpr (requires { def.mDimensionType; })
                        return dimensionIdValue(*def.mDimensionType) >= kFirstCustomDimensionId;
                    else return true;
                }(d))
                defs.emplace(key, d);
        }
    }
    if (defs.empty()) return std::optional<std::string>{};
    auto body = encode(*p).payload;
    if (body.empty()) return failed(__func__);
    return std::optional{std::move(body)};
} catch (...) {
    return failed(__func__);
}
} // namespace session
} // namespace
namespace {
template <class Manager>
Status writeDimension(Manager& mgr, DimensionProfile const& p, bool registration) {
    if constexpr (requires {
                      mgr.mDimensionNameIdStore;
                      mgr._registerCustomDimensionWithFactory(p.name, makeDimensionType(p.dimensionId));
                  }) {
        if (p.dimensionId < kFirstCustomDimensionId || p.dimensionId >= UINT16_MAX || p.name.empty()
            || !core::protocol::DimensionHeightBounds::validRange(p.bounds.minY, p.bounds.maxY)
            || !core::replay::isValidRecordedHeightRange(p.bounds.minY, p.bounds.maxY))
            return invalid(__func__);
        auto* store = resolveDimensionNameIdStore(mgr.mDimensionNameIdStore.get().get());
        if (!store) return unavailable(__func__);
        auto& names = store->mNameIdMap;
        auto  id    = DimensionIdType{static_cast<uint16_t>(p.dimensionId)};
        auto  n     = names.mRight.find(p.name);
        auto  i     = names.mLeft.find(id);
        if ((n != names.mRight.end() && dimensionIdValue(n->second) != p.dimensionId)
            || (i != names.mLeft.end() && i->second != p.name))
            return invalid(__func__);
        auto* defsPtr = dimensionDefinitionMap(mgr);
        if (!defsPtr) return unavailable(__func__);
        auto& defs = *defsPtr;
        auto  it   = defs.find(p.name);
        for (auto const& [name, d] : defs) {
            if constexpr (requires { d.mDimensionType; })
                if ((name == p.name) != (dimensionIdValue(*d.mDimensionType) == p.dimensionId))
                    return invalid(__func__);
        }
        if (it != defs.end()) {
            auto range = extractDimensionDefinitionHeightRange(it->second);
            if (!range || range->minimum != p.bounds.minY || range->maximum != p.bounds.maxY) return invalid(__func__);
        } else {
            if (registration) return invalid(__func__);
            typename std::remove_reference_t<decltype(defs)>::mapped_type def{};
            applyDimensionDefinitionFields(def, p);
            defs.emplace(p.name, std::move(def));
        }
        if (!registration || (n != names.mRight.end() && i != names.mLeft.end())) return okStatus();
        bool addedName = false;
        bool addedId   = false;
        try {
            addedName = names.mRight.emplace(p.name, id).second;
            addedId   = names.mLeft.emplace(id, p.name).second;
            mgr._registerCustomDimensionWithFactory(p.name, makeDimensionType(p.dimensionId));
        } catch (...) {
            if (addedName) names.mRight.erase(p.name);
            if (addedId) names.mLeft.erase(id);
            return failed(__func__);
        }
        if (dimensionIdValue(store->mNextCustomId) <= p.dimensionId && p.dimensionId < dimensionIdValue(store->mMaxId))
            store->mNextCustomId = DimensionIdType{static_cast<uint16_t>(p.dimensionId + 1)};
        return okStatus();
    } else return unavailable(__func__);
}
} // namespace
namespace {
namespace session {
Status installDimensionDefinition(Context& c, WorldGuard g, DimensionProfile const& p) {
    WORLD_GUARD();
    return writeDimension(local()->getLevel().getDimensionManager(), p, false);
}
Status registerDimension(Context& c, WorldGuard g, DimensionProfile const& p) {
    WORLD_GUARD();
    return writeDimension(local()->getLevel().getDimensionManager(), p, true);
}
Status launchReplayWorld(Context& c, LaunchWorldRequest const& r) try {
    if (!c.onOwner()) return wrongThread(__func__);
    c.replayReturnToStartDeadline.reset();
    auto ci    = clientInstance();
    auto model = c.screenModel.lock();
    if (!ci || !model) return unavailable(__func__);
    if (ci->isWorldActive() || ci->hasLevel() || !ci->isLeaveGameDone()
        || ci->getMinecraftGame_DEPRECATED().getServerInstance())
        return busy(__func__);
    auto id = r.levelId.empty() ? core::replay::createReplayWorldId() : r.levelId;
    if (!core::replay::isReplayWorldId(id)) return invalid(__func__);
    LevelSettings settings;
    settings.mGameType                                = GameType::Spectator;
    settings.mForceGameType                           = false;
    settings.mGenerator                               = r.voidGenerator ? GeneratorType::Void : GeneratorType::Flat;
    settings.mImmutableWorld                          = false;
    settings.mMultiplayerGameIntent                   = false;
    settings.mLANBroadcastIntent                      = false;
    settings.mDisablePlayerInteractions               = false;
    settings.mCheatsEnabled                           = true;
    settings.mCommandsEnabled                         = true;
    settings.mDefaultPermissions->mCommandPermissions = CommandPermissionLevel::Owner;
    settings.mDefaultPermissions->mPlayerPermissions  = PlayerPermissionLevel::Operator;
    settings.mDefaultSpawn                            = BlockPos(r.spawnX, r.spawnY, r.spawnZ);
    settings.mTime                                    = r.worldTime;
    settings.mSeed->mValue                            = static_cast<uint64_t>(r.seed);
    settings.mDaylightCycle                           = DaylightCycle::LockTime;
    compat::lockReplayWorldGameRules(*settings.mGameRules);
    c.launch = {NativeProgress::Pending, id, {}};
    model->startLocalServerAsync(id, r.worldName.empty() ? "Playback Replay" : r.worldName, settings);
    return okStatus();
} catch (...) {
    c.launch.progress = NativeProgress::Failed;
    c.launch.error    = "Native launch failed";
    return failed(__func__);
}
Status cancelPendingReplayLaunch(Context& c, std::string_view levelId, std::string& cancelledLevelId) {
    if (!c.onOwner()) return wrongThread(__func__);
    if (!core::replay::isReplayWorldId(levelId)) return invalid(__func__);
    if (c.launch.progress == NativeProgress::Pending && c.launch.levelId == levelId) {
        cancelledLevelId = c.launch.levelId;
        c.launch.progress = NativeProgress::Idle;
    }
    return okStatus();
}
Result<LaunchStatus> launchStatus(Context& c) {
    if (!c.onOwner()) return wrongThread(__func__);
    auto s = client::sessionState(c);
    if (c.launch.progress == NativeProgress::Pending && s.worldReady && s.levelId == c.launch.levelId && !s.levelId.empty())
        c.launch.progress = NativeProgress::Ready;
    return c.launch;
}
Status leaveReplayWorld(Context& c, WorldGuard g, std::string& cancelledLevelId) {
    WORLD_GUARD();
    auto id = local()->getLevel().getLevelId();
    if ((id != c.launch.levelId && id != cancelledLevelId) || !core::replay::isReplayWorldId(id)) return invalid(__func__);
    restorePresentation(c);
    c.replayReturnToStartDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    clientInstance()->requestLeaveGameAsync();
    if (id == cancelledLevelId) cancelledLevelId.clear();
    return okStatus();
}
bool isTransientDeleteError(std::error_code const& ec) noexcept {
    if (!ec) return false;
#ifdef _WIN32
    constexpr int kWinErrorAccessDenied     = 5;
    constexpr int kWinErrorSharingViolation = 32;
    constexpr int kWinErrorLockViolation    = 33;
    if (ec.category() == std::system_category()) {
        int const value = ec.value();
        if (value == kWinErrorAccessDenied || value == kWinErrorSharingViolation || value == kWinErrorLockViolation) {
            return true;
        }
    }
#endif
    auto const cond = ec.default_error_condition();
    return cond == std::errc::permission_denied || cond == std::errc::resource_unavailable_try_again
        || cond == std::errc::device_or_resource_busy || cond == std::errc::text_file_busy;
}
Status deleteReplayWorld(Context& c, std::string_view id) try {
    if (!c.onOwner()) return wrongThread(__func__);
    if (!core::replay::isReplayWorldId(id)) return invalid(__func__);
    auto const ci = clientInstance();
    if (!ci) return busy(__func__);
    auto& mcGame = ci->getMinecraftGame_DEPRECATED();
    if (ci->isWorldActive() || ci->hasLevel() || !ci->isLeaveGameDone() || mcGame.isInServer()
        || mcGame.getServerInstance()) {
        return busy(__func__);
    }
    auto s = client::sessionState(c);
    if (s.inWorld || s.inServer || !s.leaveDone || s.levelId == id
        || (c.launch.progress == NativeProgress::Pending && c.launch.levelId == id))
        return busy(__func__);
    if (c.worldsRoot.empty()) return unavailable(__func__);
    std::error_code ec;
    auto            root = std::filesystem::canonical(c.worldsRoot, ec);
    if (ec) return failed(__func__);
    auto path          = root / std::string(id);
    auto canonicalPath = std::filesystem::weakly_canonical(path, ec);
    if (ec) return isTransientDeleteError(ec) ? Status{busy(__func__)} : Status{failed(__func__)};
    std::error_code symEc;
    bool const      isSym = std::filesystem::is_symlink(path, symEc);
    if (canonicalPath.parent_path() != root || (!symEc && isSym)) return invalid(__func__);
    std::string const levelIdStr(id);
    try {
        auto& levelListCache = mcGame.getLevelListCache();
        if (levelListCache.hasLevelWithId(levelIdStr)) {
            levelListCache.deleteLevel(levelIdStr);
        }
    } catch (...) {
    }
    std::error_code existsEc;
    if (std::filesystem::exists(path, existsEc)) {
        std::filesystem::remove_all(path, ec);
        if (ec) {
            if (isTransientDeleteError(ec)) return busy(__func__);
            return failed(__func__);
        }
        if (std::filesystem::exists(path, existsEc) || existsEc) {
            if (!existsEc || isTransientDeleteError(existsEc)) return busy(__func__);
            return failed(__func__);
        }
    } else if (existsEc) {
        return isTransientDeleteError(existsEc) ? Status{busy(__func__)} : Status{failed(__func__)};
    }
    bool stillCached = false;
    try {
        auto& levelListCache = mcGame.getLevelListCache();
        stillCached          = levelListCache.hasLevelWithId(levelIdStr);
    } catch (...) {
    }
    if (stillCached) return busy(__func__);
    if (c.launch.levelId == id) c.launch = {};
    return okStatus();
} catch (...) {
    return failed(__func__);
}
Status changeDimension(Context& c, WorldGuard g, DimensionChangeRequest const& r) {
    WORLD_GUARD();
    if (!finite(r.spawnPos)) return invalid(__func__);
    auto t = teleportServer(c, g, r.targetDimensionId, r.spawnPos, 0, 0, [&c](Status status) {
        if (auto* e = errorOf(status)) {
            c.transition.progress = NativeProgress::Failed;
            c.transition.error    = e->reason;
        } else c.transition.progress = NativeProgress::Ready;
    });
    if (auto* e = errorOf(t)) return *e;
    c.transition              = {NativeProgress::Pending, g.sessionId, r.targetDimensionId, false, {}};
    c.transitionTargetSession = g.dimensionId == r.targetDimensionId ? g.sessionId : 0;
    return okStatus();
}
Result<DimensionStatus> dimensionStatus(Context& c) {
    if (!c.onOwner()) return wrongThread(__func__);
    auto status          = c.transition;
    status.waitingForAck = client::sessionState(c).waitingForDimensionAck;
    return status;
}
Status retryDimensionChangeAck(Context& c, WorldGuard g) {
    WORLD_GUARD();
    if (c.transition.progress == NativeProgress::Idle || c.transition.progress == NativeProgress::Failed
        || c.transitionTargetSession != g.sessionId || c.transition.targetDimensionId != g.dimensionId
        || !client::sessionState(c).waitingForDimensionAck)
        return stale(__func__);
    PlayerActionPacket ack{};
    ack.mAction    = PlayerActionType::ChangeDimensionAck;
    ack.mRuntimeId = local()->getRuntimeID();
    clientInstance()->getPacketSender().sendToServer(ack);
    return okStatus();
}

} // namespace session
} // namespace
#undef WORLD_GUARD
} // namespace playback::game::world

namespace playback::game::native {
Status prepareServerDimension(Level& level, DimensionProfile const& profile) {
    auto& manager = level.getDimensionManager();
    auto  result  = world::writeDimension(manager, profile, false);
    if (!isOk(result)) return result;
    return world::writeDimension(manager, profile, true);
}
bool dimensionBindings() {
    auto check = []<class Manager>(Manager*) constexpr {
        return requires(Manager& mgr) {
            mgr.mDimensionNameIdStore;
            mgr._registerCustomDimensionWithFactory(std::string{}, compat::makeDimensionType(1000));
        } && (requires(Manager& mgr) { mgr.mDimensionDefinitionGroup; }
              || requires(Manager& mgr) { mgr.mDimensionDefinitions; });
    };
    return check(static_cast<DimensionManager*>(nullptr));
}
} // namespace playback::game::native

namespace playback::platform::windows::drivers {
class WindowsWorldSessionDriver final : public game::IWorldSessionCap {
    game::Context& mContext;
    // A sweep or a subsequent launch can replace Context::launch before native entry finishes.
    std::string mCancelledLevelId;

public:
    explicit WindowsWorldSessionDriver(game::Context& c) : mContext(c) {}

    game::Result<bool> isWorldReady(game::WorldGuard guard) override {
        return game::world::session::isWorldReady(mContext, guard);
    }
    game::Result<game::DimensionProfile> readDimensionProfile(game::WorldGuard guard) override {
        return game::world::session::readDimensionProfile(mContext, guard);
    }
    game::Result<std::optional<std::string>> readDimensionDefinitions(game::WorldGuard guard) override {
        return game::world::session::readDimensionDefinitions(mContext, guard);
    }
    game::Status installDimensionDefinition(game::WorldGuard guard, game::DimensionProfile const& profile) override {
        return game::world::session::installDimensionDefinition(mContext, guard, profile);
    }
    game::Status registerDimension(game::WorldGuard guard, game::DimensionProfile const& profile) override {
        return game::world::session::registerDimension(mContext, guard, profile);
    }
    game::Status prepareReplayLaunchConfig(game::LaunchConfigPayloads const& payloads) override {
        return game::world::internal::prepareReplayLaunchConfig(mContext, payloads);
    }
    game::Status clearReplayLaunchConfig() override {
        return game::world::internal::clearReplayLaunchConfig(mContext);
    }
    game::Status launchReplayWorld(game::LaunchWorldRequest const& request) override {
        return game::world::session::launchReplayWorld(mContext, request);
    }
    game::Status cancelPendingReplayLaunch(std::string_view levelId) override {
        return game::world::session::cancelPendingReplayLaunch(mContext, levelId, mCancelledLevelId);
    }
    game::Result<game::LaunchStatus> launchStatus() override {
        return game::world::session::launchStatus(mContext);
    }
    game::Status leaveReplayWorld(game::WorldGuard guard) override {
        return game::world::session::leaveReplayWorld(mContext, guard, mCancelledLevelId);
    }
    game::Status changeDimension(game::WorldGuard guard, game::DimensionChangeRequest const& request) override {
        return game::world::session::changeDimension(mContext, guard, request);
    }
    game::Result<game::DimensionStatus> dimensionStatus() override {
        return game::world::session::dimensionStatus(mContext);
    }
    game::Status deleteReplayWorld(std::string_view levelId) override {
        return game::world::session::deleteReplayWorld(mContext, levelId);
    }
    game::Status retryDimensionChangeAck(game::WorldGuard guard) override {
        return game::world::session::retryDimensionChangeAck(mContext, guard);
    }
};

std::unique_ptr<game::IWorldSessionCap> makeWorldSessionDriver(game::Context& c) {
    return std::make_unique<WindowsWorldSessionDriver>(c);
}
} // namespace playback::platform::windows::drivers
