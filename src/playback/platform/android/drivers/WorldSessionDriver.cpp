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

namespace {
bool validProfile(DimensionProfile const& p) {
    return p.dimensionId >= core::protocol::kFirstCustomDimensionId && !p.name.empty()
        && p.name.find('\0') == std::string::npos
        && core::protocol::DimensionHeightBounds::validRange(p.bounds.minY, p.bounds.maxY);
}
} // namespace

} // namespace playback::game::world

namespace playback::platform::android::drivers {
using namespace game;
using namespace game::world;
using namespace game::world::internal;

class AndroidWorldSessionDriver final : public game::IWorldSessionCap {
    game::Context& mContext;
    // Protected by progress->mutex; a queued callback can outlive cancellation and an ID retry.
    std::shared_ptr<bool> mLaunchCancelled;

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
            if (!data && g.dimensionId >= core::protocol::kFirstCustomDimensionId)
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
        if (g.dimensionId >= 0 && g.dimensionId <= 2) {
            constexpr char const* names[]{"minecraft:overworld", "minecraft:nether", "minecraft:the_end"};
            return DimensionProfile{
                g.dimensionId,
                names[g.dimensionId],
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
                if (p.dimensionId == g.dimensionId && p.bounds.minY == low && p.bounds.maxY == high) return p;
        return unavailable("readDimensionProfile", "No matching live definition");
    });
}
Status AndroidWorldSessionDriver::installDimensionDefinition(WorldGuard g, DimensionProfile const& p) {
    auto& c = mContext;
    return onGameThread(c, "installDimensionDefinition", g, [&](Runtime& rt) -> Status {
        if (!validProfile(p)) return invalid("installDimensionDefinition");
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
        for (auto const& old : profiles) {
            if (old.name != p.name && old.dimensionId != p.dimensionId) continue;
            if (old.name == p.name && old.dimensionId == p.dimensionId && old.bounds.minY == p.bounds.minY
                && old.bounds.maxY == p.bounds.maxY && old.generatorType == p.generatorType) return okStatus();
            return failure(ErrorCode::Rejected, "installDimensionDefinition", "Conflicting dimension definition");
        }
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
        bool const vanilla = p.dimensionId >= 0 && p.dimensionId <= 2;
        if ((!vanilla && !validProfile(p)) || p.dimensionId >= UINT16_MAX) return invalid("registerDimension");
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
            if (range[0] != p.bounds.minY || range[1] != p.bounds.maxY)
                return failure(ErrorCode::Rejected, "registerDimension", "Conflicting live dimension bounds");
            return okStatus();
        };
        if (vanilla) {
            constexpr char const* names[]{"minecraft:overworld", "minecraft:nether", "minecraft:the_end"};
            if (p.name != names[p.dimensionId] || p.generatorType != 1)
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
        bool found = false;
        for (auto const& def : definitions) {
            if (def.name != p.name && def.dimensionId != p.dimensionId) continue;
            if (found || def.name != p.name || def.dimensionId != p.dimensionId || def.bounds.minY != p.bounds.minY
                || def.bounds.maxY != p.bounds.maxY || def.generatorType != p.generatorType)
                return failure(ErrorCode::Rejected, "registerDimension", "Conflicting dimension definition");
            found = true;
        }
        if (!found) return failure(ErrorCode::Rejected, "registerDimension", "Definition not installed");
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
                if (id == p.dimensionId && name == p.name) return okStatus();
                if (id == p.dimensionId || name == p.name)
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
        {
            std::lock_guard lock(c.mutex);
            c.returnToStartScreenDeadline.reset();
        }
        if (!core::replay::isReplayWorldId(request.levelId) || request.initialDimensionId < 0
            || request.initialDimensionId > 2)
            return invalid("launchReplayWorld");
        // Launch precedes the live Level; only the native bindings can be checked here.
        if (!rt.canLaunchReplayWorld() || (request.usePersistentChunks && !mc::persistentChunksBound(rt)))
            return unavailable("launchReplayWorld");
        auto progress = c.progress;
        {
            std::lock_guard lock(progress->mutex);
            if (rt.isInWorld() || rt.isInServer() || progress->launch.progress == NativeProgress::Pending)
                return failure(ErrorCode::Busy, "launchReplayWorld", "World active");
            mLaunchCancelled = std::make_shared<bool>(false);
            progress->launch = {NativeProgress::Pending, request.levelId, {}};
        }
        core::replay::ReplayWorldSpec spec{
            request.worldName,
            request.spawnX,
            request.spawnY,
            request.spawnZ,
            request.worldTime,
            request.seed,
            request.voidGenerator,
            request.networkVersion,
            request.enableServerResourcePacks ? core::util::utf8ToPath(request.replayFilePath) : std::filesystem::path{},
            request.initialDimensionId
        };
        rt.launchReplayWorldAsync(
            request.levelId,
            std::move(spec),
            [progress, id = request.levelId, cancelled = mLaunchCancelled](bool ok, std::string error) {
                std::lock_guard lock(progress->mutex);
                if (!*cancelled && progress->launch.progress == NativeProgress::Pending && progress->launch.levelId == id)
                    progress->launch = {ok ? NativeProgress::Ready : NativeProgress::Failed, id, std::move(error)};
            }
        );
        return okStatus();
    });
}
Status AndroidWorldSessionDriver::cancelPendingReplayLaunch(std::string_view levelId) {
    auto& c = mContext;
    return onGameThread(c, "cancelPendingReplayLaunch", {}, [&](Runtime& rt) -> Status {
        if (!core::replay::isReplayWorldId(levelId)) return invalid("cancelPendingReplayLaunch");
        std::lock_guard lock(c.progress->mutex);
        auto& launch = c.progress->launch;
        if (launch.progress == NativeProgress::Pending && launch.levelId == levelId) {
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
        if (!core::replay::isReplayWorldId(rt.activeWorldIdentity().levelId))
            return failure(ErrorCode::Rejected, "leaveReplayWorld", "Not a replay world");
        {
            std::lock_guard lock(c.progress->mutex);
            if (c.progress->cancelled) c.progress->cancelled->store(true);
            c.progress->dimension = {};
        }
        restorePresentation(c);
        {
            std::lock_guard lock(c.mutex);
            c.returnToStartScreenDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        }
        rt.requestLeaveGameAsync();
        return okStatus();
    });
}
Status AndroidWorldSessionDriver::deleteReplayWorld(std::string_view id) {
    auto& c = mContext;
    return onGameThread(c, "deleteReplayWorld", {}, [&](Runtime& rt) -> Status {
        if (!core::replay::isReplayWorldId(id) || std::filesystem::path(id).has_parent_path())
            return invalid("deleteReplayWorld");
        bool launchPending = false;
        {
            std::lock_guard lock(c.progress->mutex);
            launchPending =
                c.progress->launch.progress == NativeProgress::Pending && c.progress->launch.levelId == id;
        }
        if (launchPending || id == rt.activeWorldIdentity().levelId || rt.isInWorld() || rt.isInServer()
            || !rt.isLeaveGameDone())
            return failure(ErrorCode::Busy, "deleteReplayWorld", "World active or leave pending");
        auto root = rt.worldsRootPath();
        if (root.empty()) return unavailable("deleteReplayWorld");
        rt.deleteWorldAsync(std::string(id), root);
        return okStatus();
    });
}
Status AndroidWorldSessionDriver::changeDimension(WorldGuard g, DimensionChangeRequest const& request) {
    auto& c = mContext;
    return onGameThread(c, "changeDimension", g, [&](Runtime& rt) -> Status {
        if (!rt.canChangeDimension()) return unavailable("changeDimension");
        auto p = request.spawnPos;
        if (request.targetDimensionId < 0 || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
            return invalid("changeDimension");
        Teleport::Argument teleport{};
        teleport.generation              = nextGeneration();
        teleport.targetDimensionId       = request.targetDimensionId;
        teleport.relocateWithinDimension = g.dimensionId == teleport.targetDimensionId;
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
    auto& c = mContext;
    auto            state = client::sessionState(c);
    std::lock_guard lock(c.progress->mutex);
    auto&           d = c.progress->dimension;
    if (d.progress == NativeProgress::Pending) {
        if (d.sessionId != state.guard.sessionId) {
            d.progress = NativeProgress::Failed;
            d.error    = "Session changed";
        } else {
            d.waitingForAck = state.waitingForDimensionAck;
            if (state.worldReady && state.guard.dimensionId == d.targetDimensionId) d.progress = NativeProgress::Ready;
        }
    }
    return d;
}
Status AndroidWorldSessionDriver::retryDimensionChangeAck(WorldGuard g) {
    auto& c = mContext;
    return onGameThread(c, "retryDimensionChangeAck", g, [&](Runtime& rt) -> Status {
        auto d = std::get<DimensionStatus>(dimensionStatus());
        if (!d.waitingForAck || d.sessionId != g.sessionId || d.targetDimensionId != g.dimensionId
            || d.progress != NativeProgress::Pending)
            return failure(ErrorCode::StaleSession, "retryDimensionChangeAck", "Transition changed");
        return applied(rt.sendDimensionChangeAck(), "retryDimensionChangeAck");
    });
}

std::unique_ptr<game::IWorldSessionCap> makeWorldSessionDriver(game::Context& c) {
    return std::make_unique<AndroidWorldSessionDriver>(c);
}
} // namespace playback::platform::android::drivers
