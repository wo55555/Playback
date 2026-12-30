#include "playback/core/events/LifecycleBus.h"
#include "playback/core/protocol/WorldConfiguration.h"
#include "playback/core/model/ReplayWorldSpec.h"
#include "playback/core/replay/WorldSync.h"
#include "playback/platform/android/drivers/WorldInternal.h"

namespace playback::platform::android::mc {
bool persistentChunkCodecReady(AndroidGameRuntime const& rt) {
    auto const& a = rt.anchors();
    return rt.isPacketCodecReady() && rt.mcDeleteFn() && detail::isValidVtable(a.vtableBinaryStream, a)
        && detail::isValidVtable(a.vtableVarIntDataOutput, a);
}
bool persistentChunksBound(AndroidGameRuntime const& rt) {
    auto const& a = rt.anchors();
    return a.hasChunkSerializationAnchors() && detail::subChunkSerializationReady(a)
        && game::columnStateReady(rt) && rt.hasWorldSnapshotBinding() && persistentChunkCodecReady(rt);
}
bool persistentBlockExtractionReady(AndroidGameRuntime const& rt) {
    auto const& a = rt.anchors();
    return a.hasPersistentNbtExtractAnchors() && detail::isCodePtrInImage(a.blockPaletteGetBlockVa, a)
        && detail::isValidVtable(a.vtableCompoundTag, a)
        && (detail::isCodePtrInImage(a.compoundTagWriteVa, a) || detail::isCodePtrInImage(a.nbtIoWriteVa, a))
        && persistentChunkCodecReady(rt);
}
bool persistentItemExtractionReady(AndroidGameRuntime const& rt) {
    auto const& a = rt.anchors();
    return persistentBlockExtractionReady(rt) && game::itemRegistryReady(rt) && detail::hasPersistentNbtHooks(a)
        && detail::isCodePtrInImage(a.itemStackBaseSaveVa, a) && detail::isCodePtrInImage(a.itemStackFromTagVa, a)
        && detail::isCodePtrInImage(a.itemStackDtorVa, a);
}
} // namespace playback::platform::android::mc

namespace playback::game {
bool columnStateReady(Runtime const& rt) {
    using namespace platform::android::detail;
    auto const& a = rt.anchors();
    return a.levelChunkLoadStateOff > 0 && (a.levelChunkStateLoadedVal == 11 || a.levelChunkStateLoadedVal == 13)
        && rt.hasChunkSourceBinding() && rt.hasDimensionProfileBinding()
        && subChunkAccessReady(a);
}
bool itemRegistryReady(Runtime const& rt) {
    using namespace platform::android::detail;
    auto const& a = rt.anchors();
    return rt.isPacketCodecReady() && rt.mcDeleteFn() && rt.mcNewFn() && a.vtableBinaryStream
        && a.levelGetItemRegistrySlot >= 0 && a.itemRegistryPacketItemsOff > 0 && a.packetWriteWithModeSlot >= 0
        && isCodePtrInImage(a.weakPtrReleaseWeakVa, a) && isCodePtrInImage(a.itemRegistryPacketBuildVa, a)
        && isCodePtrInImage(a.itemDataFromRegistryVa, a) && isCodePtrInImage(a.itemRegistryPacketWriteVa, a);
}
bool definitionInsertReady(Runtime const& rt) {
    using namespace platform::android::detail;
    auto const& a = rt.anchors();
    return a.cnhDimensionDefGroupOff >= 0 && isCodePtrInImage(a.dimensionDefGroupInsertVa, a)
        && isCodePtrInImage(a.dimensionDefGroupLookupVa, a) && isCodePtrInImage(a.cnhHandleDimensionDataPacketVa, a);
}
bool registrationAnchorsReady(Runtime const& rt) {
    using namespace platform::android::detail;
    auto const& a = rt.anchors();
    return a.hasDimensionManagerAnchors() && a.dimensionManagerFactoryOff >= 0 && definitionInsertReady(rt)
        && a.dimensionManagerDefGroupOff > 0 && a.clientLevelGetDimensionSlot >= 0 && a.dimensionHeightRangeOff >= 0
        && isCodePtrInImage(a.clientLevelGetDimensionVa, a)
        && isCodePtrInImage(a.dimensionManagerRegisterVa, a) && isCodePtrInImage(a.dimensionManagerRegisterFactoryVa, a);
}
void publishLevel(void* level, void* handler, uint64_t session) {
    auto& c = activeContext();
    {
        std::lock_guard lock(c.mutex);
        if (!c.observed.session && session) {
            // Login packets may precede the first active ClientLevel by one update.
            c.observed.session = session;
        } else if (c.observed.session != session) {
            c.observed = {};
            c.observed.session = session;
        }
    }
    c.level.store(level);
    c.networkHandler.store(level ? handler : nullptr);
    c.levelSession.store(level ? session : 0);
}
} // namespace playback::game

namespace playback::game::world {
using namespace internal;

namespace internal {
void* liveLevel(WorldGuard guard) {
    auto& ctx = activeContext();
    return ctx.levelSession.load() == guard.sessionId ? ctx.level.load() : nullptr;
}
Error  invalid(char const* name) { return failure(ErrorCode::InvalidArgument, name, "Invalid native request"); }
Error  failed(char const* name) { return failure(ErrorCode::Failed, name, "Native operation failed"); }
Status applied(bool result, char const* name) {
    if (!result) return failed(name);
    return okStatus();
}
} // namespace internal

} // namespace playback::game::world

namespace playback::platform::android::detail {
[[nodiscard]] std::string formatServerBusyReason(AndroidGameRuntime const& rt, void* ci);
} // namespace playback::platform::android::detail

namespace playback::platform::android::drivers {
using namespace game;
using namespace game::world;
using namespace game::world::internal;
using core::protocol::WorldDimensionKind;
using core::protocol::WorldDimensionMatch;
using core::replay::ReplayLifecycleDecision;

namespace {
// The returned views borrow the launch status under progress->mutex.
core::replay::ReplaySessionFacts launchFacts(LaunchStatus const& launch) {
    return {
        .activeId      = {},
        .launchId      = launch.levelId,
        .cancelledId   = {},
        .launchPending = launch.progress == NativeProgress::Pending,
    };
}

core::replay::ReplaySessionFacts worldFacts(Runtime const& rt, LaunchStatus const& launch, bool serverActive) {
    auto facts            = launchFacts(launch);
    facts.inWorld         = rt.isInWorld();
    facts.inServer        = rt.isInServer();
    facts.localServerBusy = serverActive;
    facts.leaveDone       = rt.isLeaveGameDone();
    return facts;
}

std::string buildLifecycleRejectDetail(
    core::replay::ReplaySessionFacts const& facts,
    std::string_view                        id,
    bool                                    checkDeleteIds,
    std::string_view                        serverDetail
) {
    std::string detail;
    auto        append = [&](std::string_view flag) {
        if (!detail.empty()) detail += ',';
        detail += flag;
    };
    if (facts.inWorld) append("inWorld");
    if (facts.inServer) append("reportsInServer");
    if (facts.localServerBusy) {
        if (!serverDetail.empty()) append(serverDetail);
        else append("localServer");
    }
    if (!facts.leaveDone) append("!leaveDone");
    if (checkDeleteIds) {
        if (facts.activeId == id) append("activeId==id");
        if (facts.launchPending && facts.launchId == id) append("launchPending");
    } else if (facts.launchPending) {
        append("launchPending");
    }
    if (detail.empty()) detail = "busy";
    return detail;
}
} // namespace

class AndroidWorldSessionDriver final : public game::IWorldSessionCap {
    enum class DeleteProgress : std::uint8_t { Pending, Succeeded, Failed };

    struct AckFallbackState {
        std::uint64_t sessionId{};
        std::int32_t  targetDimensionId{-1};
        bool          queued{};
    };

    game::Context& mContext;
    // Protected by progress->mutex; a queued callback can outlive cancellation and an ID retry.
    std::shared_ptr<bool>                                            mLaunchCancelled;
    std::string                                                      mCancelledLevelId;
    AckFallbackState                                                 mAckFallback;
    // Shared so async delete callbacks cannot outlive the driver; guarded by progress->mutex.
    std::shared_ptr<std::unordered_map<std::string, DeleteProgress>> mDeleteStates =
        std::make_shared<std::unordered_map<std::string, DeleteProgress>>();
    std::string                                                      mLastDeleteRejectLog;
    std::chrono::steady_clock::time_point                            mLastDeleteRejectLogAt{};

    bool shouldLogDeleteReject(std::string const& key) {
        auto const now = std::chrono::steady_clock::now();
        if (mLastDeleteRejectLog != key || now - mLastDeleteRejectLogAt >= std::chrono::seconds(2)) {
            mLastDeleteRejectLog   = key;
            mLastDeleteRejectLogAt = now;
            return true;
        }
        return false;
    }

public:
    explicit AndroidWorldSessionDriver(game::Context& c) : mContext(c) {}

    Result<bool> isWorldReady(WorldGuard) override;
    Result<DimensionProfile> readDimensionProfile(WorldGuard) override;
    Result<std::optional<std::string>> readDimensionDefinitions(WorldGuard) override;
    Status installDimensionDefinition(WorldGuard, DimensionProfile const&) override;
    Status registerDimension(WorldGuard, DimensionProfile const&) override;
    Status prepareReplayLaunchConfig(LaunchConfigPayloads const&) override;
    Status clearReplayLaunchConfig() override;
    Status launchReplayWorld(LaunchWorldRequest const&) override;
    Status cancelPendingReplayLaunch(std::string_view levelId) override;
    Result<LaunchStatus> launchStatus() override;
    Status leaveReplayWorld(WorldGuard) override;
    Status changeDimension(WorldGuard, DimensionChangeRequest const&) override;
    Result<DimensionStatus> dimensionStatus() override;
    Status deleteReplayWorld(std::string_view levelId) override;
    Status retryDimensionChangeAck(WorldGuard) override;
};

Result<bool> AndroidWorldSessionDriver::isWorldReady(WorldGuard g) {
    auto& c = mContext;
    return onGameThread<bool>(c, "isWorldReady", g, [&](Runtime&) { return client::sessionState(c).worldReady; });
}
Result<std::optional<std::string>> AndroidWorldSessionDriver::readDimensionDefinitions(WorldGuard g) {
    auto& c = mContext;
    return onGameThread<std::optional<std::string>>(
        c,
        "readDimensionDefinitions",
        g,
        [&](Runtime&) -> Result<std::optional<std::string>> {
            std::lock_guard lock(c.mutex);
            if (c.observed.session != g.sessionId) return failed("readDimensionDefinitions");
            auto const& data = c.observed.definitions;
            if (!data && core::protocol::classifyWorldDimension(g.dimensionId) == WorldDimensionKind::Custom)
                return unavailable("readDimensionDefinitions", "No DimensionData for this session");
            std::vector<DimensionProfile> profiles;
            if (data && !core::protocol::parseDimensionDataPacket(*data, profiles))
                return failed("readDimensionDefinitions");
            return data;
        }
    );
}
Result<DimensionProfile> AndroidWorldSessionDriver::readDimensionProfile(WorldGuard g) {
    auto& c = mContext;
    return onGameThread<DimensionProfile>(c, "readDimensionProfile", g, [&](Runtime& rt) -> Result<DimensionProfile> {
        bool degraded    = true;
        auto [low, high] = rt.readDimensionHeightRange(g.dimensionId, &degraded);
        if (degraded) return unavailable("readDimensionProfile", "Native height range unavailable");
        if (core::protocol::classifyWorldDimension(g.dimensionId) == WorldDimensionKind::Vanilla) {
            return DimensionProfile{
                g.dimensionId,
                std::string(core::protocol::worldVanillaDimensionName(g.dimensionId)),
                {low, high, false, false},
                1
            };
        }
        auto data = readDimensionDefinitions(g);
        if (auto e = errorOf(data)) return *e;
        auto&                         bytes = std::get<0>(data);
        std::vector<DimensionProfile> profiles;
        if (bytes && core::protocol::parseDimensionDataPacket(*bytes, profiles))
            for (auto& p : profiles)
                if (p.dimensionId == g.dimensionId && core::protocol::matchesWorldDimensionBounds(p, low, high)) return p;
        return unavailable("readDimensionProfile", "No matching live definition");
    });
}
Status AndroidWorldSessionDriver::installDimensionDefinition(WorldGuard g, DimensionProfile const& p) {
    auto& c = mContext;
    return onGameThread(c, "installDimensionDefinition", g, [&](Runtime& rt) -> Status {
        if (!core::protocol::validWorldCustomProfile(p)) return invalid("installDimensionDefinition");
        if (!definitionInsertReady(rt)) return unavailable("installDimensionDefinition", "Definition anchors unresolved");
        if (!isSanePtr(liveLevel(g)) || !isSanePtr(activeContext().networkHandler.load()) || !rt.isPacketReplayReady())
            return failed("installDimensionDefinition");
        // Let the native DimensionData handler construct and insert the game's own definitions.
        std::vector<DimensionProfile> profiles;
        {
            std::lock_guard lock(c.mutex);
            if (c.observed.session != g.sessionId) return failed("installDimensionDefinition");
            if (c.observed.definitions && !core::protocol::parseDimensionDataPacket(*c.observed.definitions, profiles))
                return failed("installDimensionDefinition");
        }
        auto const match = core::protocol::matchWorldDimensionDefinitions(p, profiles);
        if (match == WorldDimensionMatch::Exact) return okStatus();
        if (match == WorldDimensionMatch::Conflict)
            return failure(ErrorCode::Rejected, "installDimensionDefinition", "Conflicting dimension definition");
        profiles.push_back(p);
        core::format::ByteBuffer wire;
        wire.writeUnsignedVarInt(static_cast<uint32_t>(profiles.size()));
        for (auto const& entry : profiles) {
            wire.writeString(entry.name);
            wire.writeVarInt(entry.bounds.maxY);
            wire.writeVarInt(entry.bounds.minY);
            wire.writeVarInt(entry.generatorType);
        }
        std::vector<DimensionProfile> decoded;
        if (!core::protocol::parseDimensionDataPacket(wire.mBuffer, decoded)) return invalid("installDimensionDefinition");
        for (size_t i = 0; i < decoded.size(); ++i)
            if (decoded[i].dimensionId != profiles[i].dimensionId) return invalid("installDimensionDefinition");
        if (!rt.injectPacketOnGameThread(ids::DimensionDataPacket, wire.mBuffer)) return failed("installDimensionDefinition");
        std::lock_guard lock(c.mutex);
        if (c.observed.session != g.sessionId) return failed("installDimensionDefinition");
        c.observed.definitions = std::move(wire.mBuffer);
        return okStatus();
    });
}
Status AndroidWorldSessionDriver::registerDimension(WorldGuard g, DimensionProfile const& p) {
    auto& c = mContext;
    return onGameThread(c, "registerDimension", g, [&](Runtime& rt) -> Status {
        bool const vanilla = core::protocol::classifyWorldDimension(p.dimensionId) == WorldDimensionKind::Vanilla;
        if (!vanilla && !core::protocol::validWorldCustomProfile(p)) return invalid("registerDimension");
        auto const& a = rt.anchors();
        auto level = liveLevel(g);
        if (&c != &activeContext() || !isSanePtr(level) || a.dimensionHeightRangeOff < 0 || a.clientLevelGetDimensionSlot < 0
            || !isCodePtrInImage(a.clientLevelGetDimensionVa, a))
            return unavailable("registerDimension", "Dimension lookup unavailable");
        auto lookup = reinterpret_cast<platform::android::GetDimensionFn>(
            resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a)
        );
        if (!lookup) return unavailable("registerDimension", "Dimension lookup unavailable");
        auto verifyLive = [&](void* dimension) -> Status {
            int16_t range[2]{};
            if (!isSanePtr(dimension)
                || !readProcessMemory(mc::stripTag(reinterpret_cast<uintptr_t>(dimension)) + a.dimensionHeightRangeOff,
                                      sizeof(range), range))
                return unavailable("registerDimension", "Live dimension unconfirmed");
            if (!core::protocol::matchesWorldDimensionBounds(p, range[0], range[1]))
                return failure(ErrorCode::Rejected, "registerDimension", "Conflicting live dimension bounds");
            return okStatus();
        };
        if (vanilla) {
            if (!core::protocol::matchesWorldVanillaProfile(p))
                return failure(ErrorCode::Rejected, "registerDimension", "Conflicting vanilla dimension");
            return verifyLive(lookup(level, p.dimensionId).ptr);
        }
        std::vector<DimensionProfile> definitions;
        {
            std::lock_guard lock(c.mutex);
            if (c.observed.session != g.sessionId || !c.observed.definitions
                || !core::protocol::parseDimensionDataPacket(*c.observed.definitions, definitions))
                return unavailable("registerDimension", "Missing installed definitions");
        }
        auto const match = core::protocol::matchWorldDimensionDefinitions(p, definitions);
        if (match == WorldDimensionMatch::Conflict)
            return failure(ErrorCode::Rejected, "registerDimension", "Conflicting dimension definition");
        if (match == WorldDimensionMatch::Missing)
            return failure(ErrorCode::Rejected, "registerDimension", "Definition not installed");
        if (auto dimension = lookup(level, p.dimensionId); dimension.ptr) return verifyLive(dimension.ptr);
        if (!registrationAnchorsReady(rt)) return unavailable("registerDimension", "Registration anchors unresolved");
        auto pointerAt = [](void* base, int32_t offset) -> void* {
            if (!isSanePtr(base) || offset < 0 || offset % alignof(void*)) return nullptr;
            auto address = mc::stripTag(reinterpret_cast<uintptr_t>(base)) + static_cast<uintptr_t>(offset);
            void* value{};
            return readProcessMemory(address, sizeof(value), &value) && isSanePtr(value) ? value : nullptr;
        };
        auto owner   = pointerAt(level, a.levelDimensionMgrPtrOff);
        auto manager = pointerAt(owner, a.levelDimensionMgrSubOff);
        auto factory = pointerAt(manager, a.dimensionManagerFactoryOff);
        auto table   = pointerAt(factory, 0);
        if (!isValidVtable(reinterpret_cast<uintptr_t>(pointerAt(manager, 0)), a)
            || !isValidVtable(reinterpret_cast<uintptr_t>(table), a)
            || !isCodePtrInImage(reinterpret_cast<uintptr_t>(pointerAt(table, 0x20)), a))
            return unavailable("registerDimension", "Dimension factory unavailable");

        // Android's DimensionDataPacket handler populates the client definition group. Unlike Windows we have
        // no direct name/ID store binding. Check the manager's embedded libc++ hash table separately.
        struct GroupHeader {
            void*  buckets;
            size_t bucketCount;
            void*  firstNode;
            size_t size;
        } header{};
        auto group = mc::stripTag(reinterpret_cast<uintptr_t>(manager)) + a.dimensionManagerDefGroupOff;
        if (group % alignof(GroupHeader) || !readProcessMemory(group, sizeof(header), &header)
            || !isSanePtr(header.buckets) || !header.bucketCount || !isSanePtr(header.firstNode) || !header.size)
            return unavailable("registerDimension", "Missing native dimension definitions");

        // Custom dimensions may stay lazy until first entry. Cache only successful factory calls.
        struct FactoryRegistrations {
            uint64_t generation{}, session{};
            void* manager{};
            std::unordered_map<int32_t, std::string> names;
        };
        static FactoryRegistrations registered;
        auto sameScope = [&] {
            return registered.generation == g.generation && registered.session == g.sessionId && registered.manager == manager;
        };
        {
            std::lock_guard lock(c.mutex);
            if (c.observed.session != g.sessionId || liveLevel(g) != level) return failed("registerDimension");
            if (!sameScope()) registered = {g.generation, g.sessionId, manager, {}};
            for (auto const& [id, name] : registered.names) {
                auto const identity = core::protocol::matchWorldDimensionIdentity(p, id, name);
                if (identity == WorldDimensionMatch::Exact) return okStatus();
                if (identity == WorldDimensionMatch::Conflict)
                    return failure(ErrorCode::Rejected, "registerDimension", "Conflicting factory registration");
            }
        }
        try {
            using RegisterFactory = void (*)(void*, std::string const*, int32_t);
            reinterpret_cast<RegisterFactory>(mc::stripTag(a.dimensionManagerRegisterFactoryVa))(
                manager, &p.name, p.dimensionId
            );
        } catch (...) {
            return failure(ErrorCode::Rejected, "registerDimension", "Factory registration failed");
        }
        if (currentGuard(c) != g || liveLevel(g) != level) return failed("registerDimension");
        if (auto dimension = lookup(level, p.dimensionId); dimension.ptr) {
            if (auto status = verifyLive(dimension.ptr); !isOk(status)) return status;
        }
        {
            std::lock_guard lock(c.mutex);
            if (!sameScope() || c.observed.session != g.sessionId || liveLevel(g) != level) return failed("registerDimension");
            registered.names.emplace(p.dimensionId, p.name);
        }
        return okStatus();
    });
}

Status AndroidWorldSessionDriver::prepareReplayLaunchConfig(LaunchConfigPayloads const& payloads) {
    auto& rt = runtime();
    rt.setReplayLaunchConfig(
        payloads.startGame,
        payloads.itemRegistry,
        payloads.resourcePacksInfo,
        payloads.resourcePackStack,
        payloads.enableServerResourcePacks
    );
    if (payloads.enableServerResourcePacks && payloads.resourcePacksInfo.empty() != payloads.resourcePackStack.empty()) {
        log::warn(mContext, "AndroidWorldSessionDriver: incomplete replay resource pack pair; using original handshake");
    }
    if (!payloads.itemRegistry.empty() || !payloads.resourcePacksInfo.empty() || !payloads.resourcePackStack.empty()) {
        log::info(
            mContext,
            "AndroidWorldSessionDriver: staged replay launch config itemRegistry={}B resourcePacksInfo={}B "
            "resourcePackStack={}B serverPacks={}",
            payloads.itemRegistry.size(),
            payloads.resourcePacksInfo.size(),
            payloads.resourcePackStack.size(),
            payloads.enableServerResourcePacks
        );
    }
    if (!payloads.startGame.empty()) {
        if (rt.anchors().hasCustomBlockRegistrationAnchors()) {
            log::info(
                mContext,
                "AndroidWorldSessionDriver: StartGame custom block registration armed ({}B)",
                payloads.startGame.size()
            );
        } else if (rt.takeStartGameAnchorWarningOnce()) {
            log::warn(
                mContext,
                "AndroidWorldSessionDriver: StartGame payload staged ({}B), but Android custom block definition "
                "registration is pending native anchors",
                payloads.startGame.size()
            );
        }
    }
    return okStatus();
}

Status AndroidWorldSessionDriver::clearReplayLaunchConfig() {
    runtime().clearReplayLaunchConfig();
    return okStatus();
}

Status AndroidWorldSessionDriver::launchReplayWorld(LaunchWorldRequest const& request) {
    auto& c = mContext;
    return onGameThread(c, "launchReplayWorld", {}, [&](Runtime& rt) -> Status {
        if (!core::replay::isValidReplayLaunchTarget(request.levelId, request.initialDimensionId))
            return invalid("launchReplayWorld");
        // Launch precedes the live Level; only the native bindings can be checked here.
        if (!rt.canLaunchReplayWorld() || (request.usePersistentChunks && !mc::persistentChunksBound(rt)))
            return unavailable("launchReplayWorld");
        bool const  serverActive = rt.isAnyServerActive();
        auto        progress     = c.progress;
        std::string busyDetail;
        {
            std::lock_guard lock(progress->mutex);
            auto const facts    = worldFacts(rt, progress->launch, serverActive);
            auto const decision = core::replay::decideReplayLaunch(
                facts, request.levelId, request.initialDimensionId
            );
            if (decision != ReplayLifecycleDecision::Allow) {
                busyDetail = buildLifecycleRejectDetail(
                    facts,
                    request.levelId,
                    /*checkDeleteIds=*/false,
                    serverActive ? platform::android::detail::formatServerBusyReason(
                                       rt, c.clientInstance.load(std::memory_order_acquire)
                                   )
                                 : std::string{}
                );
            } else {
                mLaunchCancelled = std::make_shared<bool>(false);
                progress->launch = {NativeProgress::Pending, request.levelId, {}};
            }
        }
        if (!busyDetail.empty()) {
            log::warn(
                c, "AndroidWorldSessionDriver::launchReplayWorld busy id={} reason={}", request.levelId, busyDetail
            );
            return failure(ErrorCode::Busy, "launchReplayWorld", busyDetail);
        }
        auto spec = core::protocol::makeReplayLaunchSpec(
            request,
            request.enableServerResourcePacks ? core::util::utf8ToPath(request.replayFilePath) : std::filesystem::path{}
        );
        rt.launchReplayWorldAsync(
            request.levelId,
            std::move(spec),
            [progress, id = request.levelId, cancelled = mLaunchCancelled](bool ok, std::string error) {
                std::lock_guard lock(progress->mutex);
                if (core::replay::acceptReplayLaunchCompletion(launchFacts(progress->launch), id, *cancelled))
                    progress->launch = {ok ? NativeProgress::Ready : NativeProgress::Failed, id, std::move(error)};
            }
        );
        return okStatus();
    });
}
Status AndroidWorldSessionDriver::cancelPendingReplayLaunch(std::string_view levelId) {
    auto& c = mContext;
    return onGameThread(c, "cancelPendingReplayLaunch", {}, [&](Runtime& rt) -> Status {
        std::lock_guard lock(c.progress->mutex);
        auto&      launch   = c.progress->launch;
        auto const decision = core::replay::decideReplayCancel(launchFacts(launch), levelId);
        if (decision == ReplayLifecycleDecision::Invalid) return invalid("cancelPendingReplayLaunch");
        if (decision == ReplayLifecycleDecision::Allow) {
            mCancelledLevelId = launch.levelId;
            rt.cancelPendingWorldLaunch();
            if (mLaunchCancelled) *mLaunchCancelled = true;
            launch.progress = NativeProgress::Idle;
        }
        return okStatus();
    });
}
Result<LaunchStatus> AndroidWorldSessionDriver::launchStatus() {
    auto& c = mContext;
    std::lock_guard lock(c.progress->mutex);
    return c.progress->launch;
}
Status AndroidWorldSessionDriver::leaveReplayWorld(WorldGuard g) {
    auto& c = mContext;
    return onGameThread(c, "leaveReplayWorld", g, [&](Runtime& rt) -> Status {
        auto const world = rt.activeWorldIdentity();
        {
            std::lock_guard lock(c.progress->mutex);
            auto facts        = launchFacts(c.progress->launch);
            facts.activeId    = world.levelId;
            facts.cancelledId = mCancelledLevelId;
            if (core::replay::decideReplayLeave(facts) != ReplayLifecycleDecision::Allow)
                return failure(ErrorCode::Rejected, "leaveReplayWorld", "Not a replay world");
            if (c.progress->cancelled) c.progress->cancelled->store(true);
            c.progress->dimension = {};
        }
        restorePresentation(c);
        rt.requestLeaveGameAsync();
        return okStatus();
    });
}
Status AndroidWorldSessionDriver::deleteReplayWorld(std::string_view id) {
    auto& c = mContext;
    return onGameThread(c, "deleteReplayWorld", {}, [&](Runtime& rt) -> Status {
        if (!core::replay::isReplayWorldId(id) || std::filesystem::path(id).has_parent_path())
            return invalid("deleteReplayWorld");
        bool const        serverActive = rt.isAnyServerActive();
        std::string const levelId(id);
        auto              progress = c.progress;
        auto              states   = mDeleteStates;
        if (serverActive) {
            auto const serverDetail = platform::android::detail::formatServerBusyReason(
                rt, c.clientInstance.load(std::memory_order_acquire)
            );
            bool logNow = false;
            {
                std::lock_guard lock(progress->mutex);
                logNow = shouldLogDeleteReject(levelId + ":server:" + serverDetail);
            }
            if (logNow) {
                log::warn(
                    c,
                    "AndroidWorldSessionDriver::deleteReplayWorld rejected id={} reason=Server active ({})",
                    levelId,
                    serverDetail
                );
            }
            return failure(ErrorCode::Busy, "deleteReplayWorld", "Server active: " + serverDetail);
        }
        auto const  world = rt.activeWorldIdentity();
        std::string busyDetail;
        bool        shouldLogBusy = false;
        {
            std::lock_guard lock(progress->mutex);
            auto            facts = worldFacts(rt, progress->launch, serverActive);
            facts.activeId        = world.levelId;
            auto const decision   = core::replay::decideReplayDelete(facts, id);
            if (decision == ReplayLifecycleDecision::Invalid) return invalid("deleteReplayWorld");
            if (decision != ReplayLifecycleDecision::Allow) {
                busyDetail    = buildLifecycleRejectDetail(facts, id, /*checkDeleteIds=*/true, {});
                shouldLogBusy = shouldLogDeleteReject(levelId + ":busy:" + busyDetail);
            } else if (auto it = states->find(levelId); it != states->end()) {
                if (it->second == DeleteProgress::Pending)
                    return failure(ErrorCode::Busy, "deleteReplayWorld", "Delete pending");
                auto const state = it->second;
                states->erase(it);
                if (state == DeleteProgress::Succeeded) {
                    if (progress->launch.levelId == id) progress->launch = {};
                    return okStatus();
                }
                return failure(ErrorCode::Failed, "deleteReplayWorld", "Async delete failed");
            } else {
                (*states)[levelId] = DeleteProgress::Pending;
            }
        }
        if (!busyDetail.empty()) {
            if (shouldLogBusy) {
                log::warn(
                    c,
                    "AndroidWorldSessionDriver::deleteReplayWorld rejected id={} reason={}",
                    levelId,
                    busyDetail
                );
            }
            return failure(ErrorCode::Busy, "deleteReplayWorld", "World active or leave pending: " + busyDetail);
        }
        auto root        = rt.worldsRootPath();
        auto const& a    = rt.anchors();
        bool const hasLlcHooks =
            a.llcDeleteLevelSlot >= 0 || a.llcRefreshLevelSlot >= 0 || a.llcHasLevelWithIdSlot >= 0;
        if (root.empty() || !hasLlcHooks) {
            std::lock_guard lock(progress->mutex);
            states->erase(levelId);
            return unavailable("deleteReplayWorld");
        }
        rt.deleteWorldAsync(levelId, root, [progress, states, levelId](bool ok) {
            std::lock_guard lock(progress->mutex);
            (*states)[levelId] = ok ? DeleteProgress::Succeeded : DeleteProgress::Failed;
        });
        return failure(ErrorCode::Busy, "deleteReplayWorld", "Delete pending");
    });
}
Status AndroidWorldSessionDriver::changeDimension(WorldGuard g, DimensionChangeRequest const& request) {
    auto& c = mContext;
    return onGameThread(c, "changeDimension", g, [&](Runtime& rt) -> Status {
        if (!rt.canChangeDimension()) return unavailable("changeDimension");
        auto p = request.spawnPos;
        if (!core::replay::validReplayTeleport(request.targetDimensionId, p.x, p.y, p.z))
            return invalid("changeDimension");
        Teleport::Argument teleport{};
        teleport.generation              = nextGeneration();
        teleport.targetDimensionId       = request.targetDimensionId;
        // Android keeps the dispatch session across dimensions; only relocation has an immediate target session.
        teleport.relocateWithinDimension =
            core::replay::replayInitialTargetSession(g.sessionId, g.dimensionId, teleport.targetDimensionId) != 0;
        auto& pose                       = teleport.targetPose.emplace();
        pose.x                           = p.x;
        pose.y                           = p.y;
        pose.z                           = p.z;
        pose.valid = pose.hasPosition = true;
        auto cancel                   = std::make_shared<std::atomic_bool>(false);
        teleport.cancellation.state   = cancel;
        auto progress                 = c.progress;
        {
            std::lock_guard lock(progress->mutex);
            if (progress->cancelled) progress->cancelled->store(true);
            progress->cancelled = cancel;
            progress->dimension = {NativeProgress::Pending, g.sessionId, request.targetDimensionId, false, {}};
            mAckFallback        = {};
        }
        rt.requestDimensionTeleport(std::move(teleport), [cancel, progress](auto result) {
            std::lock_guard lock(progress->mutex);
            if (cancel->load()) return;
            if (result.status != decltype(result.status)::Succeeded) {
                progress->dimension.progress = NativeProgress::Failed;
                progress->dimension.error    = "Teleport failed";
            }
        });
        return okStatus();
    });
}
Result<DimensionStatus> AndroidWorldSessionDriver::dimensionStatus() {
    auto&           c                = mContext;
    auto&           rt               = runtime();
    auto const      state            = client::sessionState(c);
    auto const      world            = rt.activeWorldIdentity();
    bool const      hasWorldIdentity = state.guard.sessionId && world.worldSessionId == state.guard.sessionId;
    bool const      tickReady        = rt.isClientTickReady();
    std::lock_guard lock(c.progress->mutex);
    auto&           d = c.progress->dimension;
    if (d.progress == NativeProgress::Pending) {
        bool const allowPendingAck = mAckFallback.queued && mAckFallback.sessionId == d.sessionId
                                  && mAckFallback.targetDimensionId == d.targetDimensionId;
        bool const worldReady = core::events::isClientWorldReadyForDimensionTransition(
            state,
            {.identity       = hasWorldIdentity,
             .tickReady      = tickReady,
             .chunkReady     = true,
             .dimensionValid = state.guard.dimensionId >= 0},
            allowPendingAck
        );
        d.progress = core::replay::pollReplayDimension({
            .progress      = d.progress,
            .targetSession = d.sessionId,
            .liveSession   = state.guard.sessionId,
            .targetId      = d.targetDimensionId,
            .liveId        = state.guard.dimensionId,
            .worldReady    = worldReady,
        });
        if (d.progress == NativeProgress::Failed) {
            d.error      = "Session changed";
            mAckFallback = {};
        } else {
            d.waitingForAck = state.waitingForDimensionAck;
            if (d.progress != NativeProgress::Pending) mAckFallback = {};
        }
    }
    return d;
}
Status AndroidWorldSessionDriver::retryDimensionChangeAck(WorldGuard g) {
    auto& c = mContext;
    return onGameThread(c, "retryDimensionChangeAck", g, [&](Runtime& rt) -> Status {
        auto d = std::get<DimensionStatus>(dimensionStatus());
        auto const decision = core::replay::decideReplayDimensionAck({
            .progress      = d.progress,
            .targetSession = d.sessionId,
            .liveSession   = g.sessionId,
            .targetId      = d.targetDimensionId,
            .liveId        = g.dimensionId,
            .waitingForAck = d.waitingForAck,
        });
        if (decision != ReplayLifecycleDecision::Allow)
            return failure(ErrorCode::StaleSession, "retryDimensionChangeAck", "Transition changed");
        auto const status = applied(rt.sendDimensionChangeAck(), "retryDimensionChangeAck");
        if (isOk(status)) {
            std::lock_guard lock(c.progress->mutex);
            auto const&     dLive = c.progress->dimension;
            if (dLive.progress == NativeProgress::Pending && dLive.sessionId == g.sessionId
                && dLive.targetDimensionId == g.dimensionId) {
                mAckFallback = {dLive.sessionId, dLive.targetDimensionId, true};
            }
        }
        return status;
    });
}

std::unique_ptr<game::IWorldSessionCap> makeWorldSessionDriver(game::Context& c) {
    return std::make_unique<AndroidWorldSessionDriver>(c);
}
} // namespace playback::platform::android::drivers
