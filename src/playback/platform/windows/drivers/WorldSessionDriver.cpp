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
#include "playback/core/events/LifecycleBus.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/model/ReplayWorldSpec.h"
#include "playback/core/replay/WorldSync.h"
#include "playback/utils/PathUtf8.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/ILevelListCache.h"
#include "mc/world/level/storage/LevelData.h"
#include <algorithm>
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
using core::protocol::WorldDimensionKind;
using core::protocol::WorldDimensionMatch;
using core::replay::RecordedDimensionHeightRange;
using core::replay::ReplayLifecycleDecision;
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
        else def.mCloudHeight = core::protocol::kWorldDefaultCloudHeight;
    }
    if constexpr (requires { def.mRenderClouds; }) {
        if (src) def.mRenderClouds = src->mRenderClouds;
    }
    if constexpr (requires { def.mPackId; }) {
        if (src) def.mPackId = src->mPackId;
    }
    if constexpr (requires { def.mDefaultBiome; }) {
        if (src) def.mDefaultBiome = src->mDefaultBiome;
        if (def.mDefaultBiome->empty()) def.mDefaultBiome = std::string{core::protocol::kWorldDefaultBiome};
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
    auto const kind = core::protocol::classifyWorldDimension(g.dimensionId);
    if (kind == WorldDimensionKind::Invalid) return unavailable(__func__);
    auto& dim = local()->getDimension();
    auto  lo = int32_t(dim.mHeightRange->mMin), hi = int32_t(dim.mHeightRange->mMax);
    if (!core::protocol::DimensionHeightBounds::validRange(lo, hi)) return unavailable(__func__);
    bool const custom = kind == WorldDimensionKind::Custom;
    DimensionProfile result{
        g.dimensionId,
        custom ? *dim.mName : std::string{core::protocol::worldVanillaDimensionName(g.dimensionId)},
        {lo, hi, custom, false}
    };
    if (custom && !core::protocol::validWorldCustomProfile(result)) return unavailable(__func__);
    if (auto* defs = dimensionDefinitionMap(local()->getLevel().getDimensionManager())) {
        if (auto it = defs->find(result.name); it != defs->end()) {
            if (custom) {
                auto const range = extractDimensionDefinitionHeightRange(it->second);
                if (!range || !core::protocol::matchesWorldDimensionBounds(result, range->minimum, range->maximum))
                    return unavailable(__func__);
            }
            result.generatorType = static_cast<int>(static_cast<GeneratorType>(it->second.mGeneratorType));
        }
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
                        return core::protocol::classifyWorldDimension(dimensionIdValue(*def.mDimensionType))
                            == WorldDimensionKind::Custom;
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
        if (!core::protocol::validWorldCustomProfile(p)
            || !core::replay::isValidRecordedHeightRange(p.bounds.minY, p.bounds.maxY))
            return invalid(__func__);
        auto* store = resolveDimensionNameIdStore(mgr.mDimensionNameIdStore.get().get());
        if (!store) return unavailable(__func__);
        auto& names = store->mNameIdMap;
        auto  id    = DimensionIdType{static_cast<uint16_t>(p.dimensionId)};
        auto  n     = names.mRight.find(p.name);
        auto  i     = names.mLeft.find(id);
        auto conflicts = [&](auto const& storedId, auto const& name) {
            return core::protocol::matchWorldDimensionIdentity(p, dimensionIdValue(storedId), name)
                == WorldDimensionMatch::Conflict;
        };
        if ((n != names.mRight.end() && conflicts(n->second, n->first))
            || (i != names.mLeft.end() && conflicts(i->first, i->second)))
            return invalid(__func__);
        auto* defsPtr = dimensionDefinitionMap(mgr);
        if (!defsPtr) return unavailable(__func__);
        auto& defs = *defsPtr;
        std::vector<DimensionProfile> candidates;
        for (auto const& [name, d] : defs) {
            // Older SDKs key definitions solely by name.
            auto definitionId = p.dimensionId;
            if constexpr (requires { d.mDimensionType; }) definitionId = dimensionIdValue(*d.mDimensionType);
            else if (name != p.name) continue;
            if (core::protocol::matchWorldDimensionIdentity(p, definitionId, name) == WorldDimensionMatch::Missing)
                continue;
            auto const range = extractDimensionDefinitionHeightRange(d);
            if (!range) return invalid(__func__);
            candidates.push_back({
                definitionId,
                name,
                {range->minimum, range->maximum, true, false},
                static_cast<int>(static_cast<GeneratorType>(d.mGeneratorType))
            });
        }
        auto const match = core::protocol::matchWorldDimensionDefinitions(p, candidates);
        if (match == WorldDimensionMatch::Conflict) return invalid(__func__);
        if (match == WorldDimensionMatch::Missing) {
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
core::replay::ReplaySessionFacts launchFacts(Context const& c) {
    return {.launchId = c.launch.levelId, .launchPending = c.launch.progress == NativeProgress::Pending};
}
Status launchReplayWorld(Context& c, LaunchWorldRequest const& r) try {
    if (!c.onOwner()) return wrongThread(__func__);
    if (!core::replay::isValidReplayLaunchTarget(r.levelId, r.initialDimensionId)) return invalid(__func__);
    auto ci    = clientInstance();
    auto model = c.screenModel.lock();
    if (!ci || !model) return unavailable(__func__);
    auto       facts    = launchFacts(c);
    facts.inWorld       = ci->isWorldActive() || ci->hasLevel();
    facts.leaveDone     = ci->isLeaveGameDone();
    facts.inServer      = bool(ci->getMinecraftGame_DEPRECATED().getServerInstance());
    auto const decision = core::replay::decideReplayLaunch(facts, r.levelId, r.initialDimensionId);
    if (decision == ReplayLifecycleDecision::Invalid) return invalid(__func__);
    if (decision != ReplayLifecycleDecision::Allow) return busy(__func__);
    auto const spec = core::protocol::makeReplayLaunchSpec(
        r, r.enableServerResourcePacks ? core::util::utf8ToPath(r.replayFilePath) : std::filesystem::path{}
    );
    auto const rules = core::replay::replayCreationRules(spec.useVoidGenerator);
    if (rules.mode != core::replay::ReplayCreationMode::Spectator
        || rules.commands != core::replay::ReplayCommandAccess::Owner
        || rules.player != core::replay::ReplayPlayerAccess::Operator)
        return invalid(__func__);
    LevelSettings settings;
    switch (rules.generator) {
    case core::replay::ReplayCreationGenerator::Void: settings.mGenerator = GeneratorType::Void; break;
    case core::replay::ReplayCreationGenerator::Flat: settings.mGenerator = GeneratorType::Flat; break;
    default: return invalid(__func__);
    }
    settings.mGameType                                = GameType::Spectator;
    settings.mForceGameType                           = rules.forceMode;
    settings.mImmutableWorld                          = rules.immutable;
    settings.mMultiplayerGameIntent                   = rules.multiplayer;
    settings.mLANBroadcastIntent                      = rules.lan;
    settings.mDisablePlayerInteractions               = rules.disableInteractions;
    settings.mCheatsEnabled                           = rules.cheatsEnabled;
    settings.mCommandsEnabled                         = rules.commandsEnabled;
    settings.mDefaultPermissions->mCommandPermissions = CommandPermissionLevel::Owner;
    settings.mDefaultPermissions->mPlayerPermissions  = PlayerPermissionLevel::Operator;
    settings.mDefaultSpawn                            = BlockPos(spec.spawnX, spec.spawnY, spec.spawnZ);
    settings.mTime                                    = static_cast<int32_t>(spec.timeOfDay);
    settings.mSeed->mValue                            = static_cast<uint64_t>(spec.randomSeed);
    if (rules.lockTime) settings.mDaylightCycle = DaylightCycle::LockTime;
    if (rules.lockGameRules) compat::lockReplayWorldGameRules(*settings.mGameRules);
    c.launch = {NativeProgress::Pending, r.levelId, {}};
    model->startLocalServerAsync(r.levelId, spec.levelName, settings);
    return okStatus();
} catch (...) {
    c.launch.progress = NativeProgress::Failed;
    c.launch.error    = "Native launch failed";
    return failed(__func__);
}
Status cancelPendingReplayLaunch(Context& c, std::string_view levelId, std::string& cancelledLevelId) {
    if (!c.onOwner()) return wrongThread(__func__);
    auto const decision = core::replay::decideReplayCancel(launchFacts(c), levelId);
    if (decision == ReplayLifecycleDecision::Invalid) return invalid(__func__);
    if (decision == ReplayLifecycleDecision::Allow) {
        cancelledLevelId = c.launch.levelId;
        c.launch.progress = NativeProgress::Idle;
    }
    return okStatus();
}
Result<LaunchStatus> launchStatus(Context& c, std::string_view cancelledLevelId) {
    if (!c.onOwner()) return wrongThread(__func__);
    auto s = client::sessionState(c);
    if (s.worldReady && !s.levelId.empty()
        && core::replay::acceptReplayLaunchCompletion(launchFacts(c), s.levelId, s.levelId == cancelledLevelId))
        c.launch.progress = NativeProgress::Ready;
    return c.launch;
}
Status leaveReplayWorld(Context& c, WorldGuard g, std::string& cancelledLevelId) {
    WORLD_GUARD();
    auto id = local()->getLevel().getLevelId();
    auto facts        = launchFacts(c);
    facts.activeId    = id;
    facts.cancelledId = cancelledLevelId;
    if (core::replay::decideReplayLeave(facts) != ReplayLifecycleDecision::Allow) return invalid(__func__);
    restorePresentation(c);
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
    auto const s    = client::sessionState(c);
    auto facts      = launchFacts(c);
    facts.activeId  = s.levelId;
    facts.inWorld   = s.inWorld;
    facts.inServer  = s.inServer;
    facts.leaveDone = s.leaveDone;
    auto const decision = core::replay::decideReplayDelete(facts, id);
    if (decision == ReplayLifecycleDecision::Invalid) return invalid(__func__);
    if (decision != ReplayLifecycleDecision::Allow) return busy(__func__);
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
struct AckFallbackState {
    std::uint64_t sessionId{};
    std::int32_t  targetDimensionId{};
    bool          queued{};
};

Status changeDimension(
    Context& c, WorldGuard g, DimensionChangeRequest const& r, AckFallbackState& ackFallback
) {
    WORLD_GUARD();
    if (!core::replay::validReplayTeleport(r.targetDimensionId, r.spawnPos.x, r.spawnPos.y, r.spawnPos.z))
        return invalid(__func__);
    auto t = teleportServer(c, g, r.targetDimensionId, r.spawnPos, 0, 0, [&c](Status status) {
        if (auto* e = errorOf(status)) {
            std::lock_guard lock(c.mutex);
            c.transition.progress = NativeProgress::Failed;
            c.transition.error    = e->reason;
        }
    });
    if (auto* e = errorOf(t)) return *e;
    ackFallback = {};
    std::lock_guard lock(c.mutex);
    c.transition              = {NativeProgress::Pending, g.sessionId, r.targetDimensionId, false, {}};
    c.transitionTargetSession =
        core::replay::replayInitialTargetSession(g.sessionId, g.dimensionId, r.targetDimensionId);
    return okStatus();
}
core::replay::ReplayDimensionFacts dimensionFacts(Context& c, AckFallbackState const& ackFallback) {
    auto* const p          = local();
    bool const  chunkReady = p && bool(p->getDimension().mChunkSource);
    // A same-dimension relocation can already have a renderable world before the server dispatch completes.
    std::lock_guard lock(c.mutex);
    auto const& s = c.session;
    bool const  allowPendingAck = ackFallback.queued && ackFallback.sessionId == c.transition.sessionId
                               && ackFallback.targetDimensionId == c.transition.targetDimensionId;
    bool const  worldReady = !c.serverPending
        && core::events::isClientWorldReadyForDimensionTransition(
            s,
            {.identity       = s.guard.sessionId != 0,
             .tickReady      = true,
             .chunkReady     = chunkReady,
             .dimensionValid = s.guard.dimensionId >= 0},
            allowPendingAck
        );
    return {
        .progress      = c.transition.progress,
        .targetSession = c.transitionTargetSession,
        .liveSession   = s.guard.sessionId,
        .targetId      = c.transition.targetDimensionId,
        .liveId        = s.guard.dimensionId,
        .worldReady    = worldReady,
        .waitingForAck = s.waitingForDimensionAck,
    };
}
Result<DimensionStatus> dimensionStatus(Context& c, AckFallbackState& ackFallback) {
    if (!c.onOwner()) return wrongThread(__func__);
    auto const      facts = dimensionFacts(c, ackFallback);
    DimensionStatus status;
    {
        std::lock_guard lock(c.mutex);
        status = c.transition;
    }
    status.progress      = core::replay::pollReplayDimension(facts);
    status.waitingForAck = facts.waitingForAck;
    if (status.progress == NativeProgress::Failed || status.progress == NativeProgress::Idle) ackFallback = {};
    return status;
}
Status retryDimensionChangeAck(Context& c, WorldGuard g, AckFallbackState& ackFallback) {
    WORLD_GUARD();
    if (core::replay::decideReplayDimensionAck(dimensionFacts(c, ackFallback)) != ReplayLifecycleDecision::Allow)
        return stale(__func__);
    PlayerActionPacket ack{};
    ack.mAction    = PlayerActionType::ChangeDimensionAck;
    ack.mRuntimeId = local()->getRuntimeID();
    clientInstance()->getPacketSender().sendToServer(ack);
    std::lock_guard lock(c.mutex);
    if (c.transition.progress == NativeProgress::Pending && c.transitionTargetSession == g.sessionId
        && c.transition.targetDimensionId == g.dimensionId) {
        ackFallback = {c.transition.sessionId, c.transition.targetDimensionId, true};
    }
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
            mgr._registerCustomDimensionWithFactory(
                std::string{}, compat::makeDimensionType(core::protocol::kFirstCustomDimensionId)
            );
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
    std::string                                   mCancelledLevelId;
    game::world::session::AckFallbackState        mAckFallback;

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
        return game::world::session::launchStatus(mContext, mCancelledLevelId);
    }
    game::Status leaveReplayWorld(game::WorldGuard guard) override {
        return game::world::session::leaveReplayWorld(mContext, guard, mCancelledLevelId);
    }
    game::Status changeDimension(game::WorldGuard guard, game::DimensionChangeRequest const& request) override {
        return game::world::session::changeDimension(mContext, guard, request, mAckFallback);
    }
    game::Result<game::DimensionStatus> dimensionStatus() override {
        return game::world::session::dimensionStatus(mContext, mAckFallback);
    }
    game::Status deleteReplayWorld(std::string_view levelId) override {
        return game::world::session::deleteReplayWorld(mContext, levelId);
    }
    game::Status retryDimensionChangeAck(game::WorldGuard guard) override {
        return game::world::session::retryDimensionChangeAck(mContext, guard, mAckFallback);
    }
};

std::unique_ptr<game::IWorldSessionCap> makeWorldSessionDriver(game::Context& c) {
    return std::make_unique<WindowsWorldSessionDriver>(c);
}
} // namespace playback::platform::windows::drivers
