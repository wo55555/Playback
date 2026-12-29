#include "playback/platform/android/drivers/WorldInternal.h"
#include "playback/core/recording/RecordingTypes.h"
#include "playback/core/replay/ReplayActorAnimPolicy.h"
#include "playback/core/replay/ReplayAnimTickCoordinator.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/EntityRenderPoseStore.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"

#include <mutex>

namespace playback::platform::android::mc {
void syncReplayPoseFlags(void* actor, std::optional<bool> grounded, bool stepGlide, bool snap);
std::optional<bool> itemUseTicksDuringMovement(uintptr_t actor);
}

namespace playback::game::world::internal {
namespace {
constexpr int kInventoryContainer = core::replay::kSnapshotInventoryContainerOrder[0];
constexpr int kArmorContainer     = core::replay::kSnapshotInventoryContainerOrder[1];
constexpr int kOffhandContainer   = core::replay::kSnapshotInventoryContainerOrder[2];
static_assert(core::replay::kHotbarSlotCount <= core::replay::kInventorySlotCount);

using core::replay::ReplayHudStage;
constexpr auto kHudOrder = core::replay::replayHudOrder(core::replay::ReplayHudPath::ObservedAndLive);
// Only the observed prefix runs under the observation lock.
constexpr auto kObservedHud = kHudOrder.first<2>();
constexpr auto kLiveHud     = kHudOrder.subspan<kObservedHud.size()>();
static_assert(
    kObservedHud[0] == ReplayHudStage::ObservedInventory && kObservedHud[1] == ReplayHudStage::ObservedEquipment
);

bool captureLocalMainHand(
    Context&,
    WorldGuard,
    Runtime&,
    void*,
    uint64_t,
    ActorCaptureOptions const&,
    ActorCaptureBatch&
);
}
} // namespace playback::game::world::internal

namespace playback::platform::android::drivers {
using namespace game;
using namespace game::world;
using namespace game::world::internal;

class AndroidWorldActorDriver final : public game::IActorAccessCap {
    game::Context& mContext;
    core::replay::ItemUseTickTracker mItemUse;
    WorldGuard mUseGuard{};
    std::weak_ptr<core::replay::EntityRenderPoseStore> mUseStore;
    int64_t mUseTick{-1};
    struct Track {
        uint64_t runtimeId{}, registry{};
        uint32_t entity{};
        core::replay::ReplayTrackState state{};

        bool matches(uint64_t rid, ProbeResult const& key) const noexcept {
            return runtimeId == rid && registry == key.registry && entity == key.entityId;
        }
    };
    std::unordered_map<int64_t, Track> mTracks;
    bool syncAnimations(Runtime&, WorldGuard, std::optional<bool> bulk, bool hold);
    void syncUse(Runtime&, void*, int64_t, bool hold);

public:
    explicit AndroidWorldActorDriver(game::Context& c) : mContext(c) {}

    void setEntityPoseSampler(core::replay::EntityPoseSampler) noexcept override;
    Result<world::ActorCaptureBatch> captureActorStates(WorldGuard, world::ActorCaptureOptions const&) override;
    Result<std::optional<ActorState>> readLocalActor(WorldGuard, ActorDetail) override;
    Result<std::vector<ActorKey>> enumerateActors(WorldGuard) override;
    Result<std::optional<ActorState>> readActorState(WorldGuard, ActorKey, ActorDetail) override;
    Result<std::vector<Packet>> readInventoryAndHud(WorldGuard, ActorKey) override;
    Result<std::string> serializeItemRegistry(WorldGuard) override;
    Status applyEntityMoveSample(WorldGuard, core::format::EntityMoveSample const&) override;
    Status resetEntityInterpolation(WorldGuard, std::uint64_t runtimeId) override;
    Status holdItemUseBetweenTicks(WorldGuard) override;
    Status finishReplayActorTick(WorldGuard, bool bulkCatchUp) override;
};

Result<std::string> AndroidWorldActorDriver::serializeItemRegistry(WorldGuard g) {
    auto& c = mContext;
    return onGameThread<std::string>(c, "serializeItemRegistry", g, [&](Runtime& rt) -> Result<std::string> {
        auto const& a     = rt.anchors();
        auto        level = liveLevel(g);
        if (!isSanePtr(level) || !itemRegistryReady(rt))
            return unavailable("serializeItemRegistry", "Live registry construction unavailable");
        // ItemRegistryRef owns a weak reference, not a shared owner. Non-trivial return selects x8.
        struct ItemRegistryRef {
            void* ptr;
            void* control;
            ~ItemRegistryRef() noexcept {}
        };
        static_assert(sizeof(ItemRegistryRef) == 16 && !std::is_trivially_destructible_v<ItemRegistryRef>);
        using GetRegistry = ItemRegistryRef (*)(void*);
        auto getter = reinterpret_cast<GetRegistry>(resolveInstanceVtableFn(level, a.levelGetItemRegistrySlot, 0, a));
        if (!getter) return unavailable("Level::getItemRegistry");
        auto registry = getter(level);
        if (!isSanePtr(registry.control)) return unavailable("Level::getItemRegistry");
        std::unique_ptr<void, DeleteVoidFn> weak(
            registry.control,
            reinterpret_cast<DeleteVoidFn>(mc::stripTag(a.weakPtrReleaseWeakVa))
        );
        auto owners = reinterpret_cast<int64_t const*>(static_cast<uint8_t*>(registry.control) + sizeof(void*));
        if (!isSanePtr(registry.ptr) || __atomic_load_n(owners, __ATOMIC_ACQUIRE) < 0)
            return unavailable("Level::getItemRegistry");
        ScopedMcSharedPtr packet(rt.createNativePacket(ids::ItemRegistryPacket));
        if (!isSanePtr(packet.sp.ptr)
            || resolveInstanceVtableFn(packet.sp.ptr, a.packetWriteWithModeSlot, 0, a)
                   != mc::stripTag(a.itemRegistryPacketWriteVa))
            return unavailable("ItemRegistryPacket::write");
        // The builder calls ItemData::fromItemRegistry and constructs a complete packet. Reuse the
        // factory allocation only after destroying its empty object with the non-deleting destructor.
        auto destroy = reinterpret_cast<DeleteVoidFn>(resolveInstanceVtableFn(packet.sp.ptr, 0, 0, a));
        if (!destroy) return unavailable("ItemRegistryPacket::~ItemRegistryPacket");
        destroy(packet.sp.ptr);
        using Build = void (*)(void*, void*, void*);
        reinterpret_cast<Build>(mc::stripTag(a.itemRegistryPacketBuildVa))(
            packet.sp.ptr,
            registry.ptr,
            registry.control
        );
        auto items = readField<uintptr_t>(packet.sp.ptr, a.itemRegistryPacketItemsOff);
        auto end   = readField<uintptr_t>(packet.sp.ptr, a.itemRegistryPacketItemsOff + sizeof(void*));
        if (!isSaneAddr(items) || end <= items) return failed("ItemData::fromItemRegistry");
        // The normal Packet::write entry supplies the mode to the verified writeWithMode slot.
        auto body = rt.writeNativePacket(packet.sp.ptr);
        if (!core::protocol::validateItemRegistryPacket(body)) return failed("ItemRegistryPacket::write");
        return body;
    });
}

Result<std::vector<ActorKey>> AndroidWorldActorDriver::enumerateActors(WorldGuard g) {
    auto& c = mContext;
    return onGameThread<std::vector<ActorKey>>(
        c,
        "enumerateActors",
        g,
        [&](Runtime& rt) -> Result<std::vector<ActorKey>> {
            if (!rt.hasActorEnumerationBinding()) return unavailable("enumerateActors");
            std::vector<ActorKey> keys;
            for (auto const& actor : rt.enumerateLiveActorsOnGameThread(g.dimensionId))
                keys.push_back({actor.uniqueId, actor.runtimeId});
            return keys;
        }
    );
}

} // namespace playback::platform::android::drivers

namespace playback::game::world {
using namespace internal;
namespace {
template <class T> bool snapshotField(void const* base, int32_t offset, T& out) {
    return isSanePtr(base) && offset >= 0
        && readProcessMemory(mc::stripTag(reinterpret_cast<uintptr_t>(base)) + offset, sizeof(T), &out);
}

void* snapshotActor(Runtime& rt, WorldGuard g, ActorKey key) {
    if (!key.uniqueId || key.uniqueId == -1 || !key.runtimeId || key.runtimeId == UINT64_MAX) return nullptr;
    auto const& a = rt.anchors();
    auto level = liveLevel(g);
    if (!rt.isOnGameThread() || !isSanePtr(level) || !isCodePtrInImage(a.levelFetchEntityVa, a)
        || !isCodePtrInImage(a.levelGetRuntimeEntityVa, a)) return nullptr;
    using Fetch = void* (*)(void*, int64_t, bool);
    using Lookup = void* (*)(void*, uint64_t, bool);
    auto raw = reinterpret_cast<Fetch>(mc::stripTag(a.levelFetchEntityVa))(level, key.uniqueId, false);
    uintptr_t vt{};
    if (!snapshotField(raw, 0, vt) || !isValidVtable(vt, a)
        || raw != reinterpret_cast<Lookup>(mc::stripTag(a.levelGetRuntimeEntityVa))(level, key.runtimeId, false))
        return nullptr;
    return raw;
}

Status buildSpawn(Context& c, WorldGuard g, Runtime& rt, void* raw, ActorState& actor, char const* operation) {
    auto const& a = rt.anchors();
    auto create = reinterpret_cast<ActorTryCreateAddActorPacketFn>(
        resolveInstanceVtableFn(raw, a.actorTryCreateAddActorPacketSlot, 0, a)
    );
    if (create) {
        auto packet = create(raw);
        if (isSanePtr(packet.ptr)) {
            auto destroy = reinterpret_cast<DeleteVoidFn>(resolveInstanceVtableFn(packet.ptr, 1, 0, a));
            if (!destroy) return unavailable(operation, "Packet destructor unresolved");
            std::unique_ptr<void, DeleteVoidFn> owner(packet.ptr, destroy);
            auto id   = getPacketId(packet.ptr, a);
            auto body = rt.writeNativePacket(packet.ptr);
            if (id > 0 && id <= UINT16_MAX && !body.empty())
                actor.spawnPacket = Packet{static_cast<uint16_t>(id), std::move(body)};
        }
    }
    return applied(syncSpawn(c, g, rt, raw, actor), operation);
}
} // namespace

} // namespace playback::game::world

namespace playback::platform::android::drivers {
Result<ActorCaptureBatch> AndroidWorldActorDriver::captureActorStates(WorldGuard g, ActorCaptureOptions const& options) {
    auto& c = mContext;
    constexpr auto operation = "captureActorStates";
    return onGameThread<ActorCaptureBatch>(c, operation, g, [&](Runtime& rt) -> Result<ActorCaptureBatch> {
        if (!rt.hasActorEnumerationBinding()) return unavailable(operation);
        auto* level = liveLevel(g);
        if (!isSanePtr(level)) return unavailable(operation, "Level unavailable");
        ActorKey local{};
        if (options.includeLocalActor) {
            auto const identity = rt.readLocalIdentity();
            if (identity.worldSessionId != g.sessionId || !identity.isValid())
                return unavailable(operation, "Untrusted identity");
            local = {*identity.uniqueId, *identity.runtimeId};
        }

        std::unordered_set<ActorKey, mc::ActorKeyHash> known;
        known.reserve(options.knownActors.size());
        known.insert(options.knownActors.begin(), options.knownActors.end());
        ActorCaptureBatch batch;
        batch.actors.reserve(known.size());
        auto const exclude = options.excludeActor;
        Status     status  = okStatus();
        auto capture = [&](void* raw, ActorState&& actor) {
            ActorKey const key{actor.uniqueId, actor.runtimeId};
            bool const excluded = (exclude.uniqueId && key.uniqueId == exclude.uniqueId)
                               || (exclude.runtimeId && key.runtimeId == exclude.runtimeId);
            auto const plan = core::replay::planActorCapture(
                key == local,
                excluded,
                known.contains(key),
                options.includeLocalActor,
                options.localDetail == ActorDetail::WithSpawn,
                options.unknownDetail == ActorDetail::WithSpawn
            );
            if (!plan.includeActor && !plan.captureLocal) return true;

            if (plan.captureLocal && options.previousLocalSlot
                && !captureLocalMainHand(c, g, rt, raw, key.runtimeId, options, batch)) {
                status = failure(ErrorCode::Failed, operation, "Unable to capture selected item");
                return false;
            }

            if (plan.readMetadata && !mc::readActorMetadata(raw, actor)) return true;
            if (plan.emitActorSpawn || plan.emitLocalSpawn) {
                if (mc::stripTag(snapshotActor(rt, g, key)) != mc::stripTag(raw)) {
                    status = failed(operation);
                    return false;
                }
                status = buildSpawn(c, g, rt, raw, actor, operation);
                if (!isOk(status)) return false;
            }
            if (plan.captureLocal) {
                if (!plan.includeActor) batch.localActor = std::move(actor);
                else batch.localActor = actor;
                auto const& a = rt.anchors();
                uint8_t swinging{};
                int32_t swingTime{};
                if (a.mobSwingingOff >= 0 && a.mobSwingTimeOff >= 0
                    && snapshotField(raw, a.mobSwingingOff, swinging) && snapshotField(raw, a.mobSwingTimeOff, swingTime)) {
                    batch.localActor->swinging  = swinging != 0;
                    batch.localActor->swingTime = swingTime;
                }
                if (!plan.includeActor) return true;
                if (plan.stripLocalSpawn) batch.localActor->spawnPacket.reset();
                if (plan.stripActorSpawn) actor.spawnPacket.reset();
            }
            batch.actors.push_back(std::move(actor));
            return true;
        };
        if (!mc::visitActorPoses(rt, level, g.dimensionId, capture)) {
            if (auto e = errorOf(status)) return *e;
            return failed(operation);
        }
        // Some runtime lists omit the local player. Resolve just that identity in the guarded level.
        if (options.includeLocalActor && !batch.localActor) {
            auto const sharesLocalId = [&](ActorState const& actor) {
                return actor.uniqueId == local.uniqueId || actor.runtimeId == local.runtimeId;
            };
            if (std::any_of(batch.actors.begin(), batch.actors.end(), sharesLocalId)) return batch;
            if (auto* raw = snapshotActor(rt, g, local)) {
                auto actor = mc::readActorPose(raw, rt.anchors(), g.dimensionId, local);
                if (actor && !capture(raw, std::move(*actor))) return std::get<Error>(status);
            }
        }
        return batch;
    });
}

Result<std::optional<ActorState>> AndroidWorldActorDriver::readActorState(WorldGuard g, ActorKey key, ActorDetail detail) {
    auto& c = mContext;
    return onGameThread<std::optional<ActorState>>(
        c,
        "readActorState",
        g,
        [&](Runtime& rt) -> Result<std::optional<ActorState>> {
            auto const& a = rt.anchors();
            if (!isSanePtr(liveLevel(g)) || !isCodePtrInImage(a.levelFetchEntityVa, a)
                || !isCodePtrInImage(a.levelGetRuntimeEntityVa, a)
                || a.actorIsAliveSlot < 0 || a.actorRemovedOff < 0 || a.actorStateVectorOff < 0 || a.actorRotationOff < 0
                || (detail == ActorDetail::WithSpawn && a.actorTryCreateAddActorPacketSlot < 0))
                return unavailable("readActorState");
            auto* raw = snapshotActor(rt, g, key);
            if (!raw) return std::optional<ActorState>{};
            auto actor = mc::readActorPose(raw, a, g.dimensionId, key);
            if (!actor || !mc::readActorMetadata(raw, *actor)) return std::optional<ActorState>{};
            if (detail == ActorDetail::WithSpawn) {
                auto status = buildSpawn(c, g, rt, raw, *actor, "readActorState");
                if (auto e = errorOf(status)) return *e;
            }
            return actor;
        }
    );
}
Result<std::optional<ActorState>> AndroidWorldActorDriver::readLocalActor(WorldGuard g, ActorDetail detail) {
    auto& c = mContext;
    auto state = client::sessionState(c);
    if (!state.localIdentityTrusted) return unavailable("readLocalActor", "Untrusted identity");
    return readActorState(g, {state.localActorId, state.localRuntimeId}, detail);
}
Result<std::vector<Packet>> AndroidWorldActorDriver::readInventoryAndHud(WorldGuard g, ActorKey key) {
    auto& c = mContext;
    return onGameThread<std::vector<Packet>>(c, "readInventoryAndHud", g, [&](Runtime& rt) -> Result<std::vector<Packet>> {
        auto actor = readActorState(g, key, ActorDetail::Pose);
        if (auto e = errorOf(actor)) return *e;
        if (!std::get<0>(actor) || !std::get<0>(actor)->isPlayer) return invalid("readInventoryAndHud");
        std::vector<Packet> packets;
        auto local = rt.readLocalIdentity();
        auto raw = snapshotActor(rt, g, key);
        if (!raw) {
            playback::log::warn(c, "readInventoryAndHud failed at step=snapshotActor");
            return failure(ErrorCode::Failed, "readInventoryAndHud", "snapshotActor failed");
        }
        {
            // No native calls under the observation lock. Full container images precede slot overrides.
            std::lock_guard lock(c.mutex);
            if (c.observed.session == g.sessionId) {
                bool const isLocal = local.worldSessionId == g.sessionId && local.uniqueId == key.uniqueId
                                  && local.runtimeId == key.runtimeId;
                for (auto stage : kObservedHud) {
                    if (stage == ReplayHudStage::ObservedInventory) {
                        if (!isLocal) continue;
                        for (auto const& [slot, packet] : c.observed.inventory) {
                            auto const container = slot >> 8;
                            if (container == kOffhandContainer || container == kArmorContainer) packets.push_back(packet);
                        }
                        continue;
                    }
                    // The shared observer separates hands and keeps full merged attribute records for snapshots.
                    constexpr uint16_t offhandKey  = ids::PlayerEquipment | 0x8000u;
                    constexpr uint32_t offhandBase = kOffhandContainer << 8;
                    bool const hasOffhand = isLocal && (c.observed.inventory.contains(offhandBase)
                                                     || c.observed.inventory.contains(offhandBase + 1));
                    for (auto const& [identity, packet] : c.observed.equipment) {
                        if (identity.second != key.runtimeId) continue;
                        if (packet.packetId == ids::PlayerEquipment
                            && !core::replay::shouldUseObservedEquipmentSlot(identity.first == offhandKey, hasOffhand))
                            continue;
                        packets.push_back(packet);
                    }
                }
            }
        }
        std::string failStep;
        if (!appendLiveHud(c, g, rt, raw, *std::get<0>(actor), packets, &failStep)) {
            if (failStep.empty()) failStep = "appendLiveHud";
            playback::log::warn(c, "readInventoryAndHud failed at step={}", failStep);
            return failure(ErrorCode::Failed, "readInventoryAndHud", std::move(failStep));
        }
        return packets;
    });
}

} // namespace playback::platform::android::drivers

namespace playback::game::world::internal {
namespace {
// Equipment carries network IDs. Resolve names once per world, never retain a native registry or actor pointer.
auto const& itemNames(Context& c, WorldGuard g) {
    static thread_local WorldGuard cached{};
    static thread_local std::unordered_map<int32_t, std::string> names;
    if (cached != g || names.empty()) {
        auto registry = serializeItemRegistry(c, g);
        if (errorOf(registry)) throw BadUpdate{};
        UpdateReader in{std::get<std::string>(registry)};
        std::unordered_map<int32_t, std::string> next;
        std::string scratch;
        for (auto n = in.word(); n; --n) {
            auto name = in.take(in.word());
            auto key = in.fixed<int16_t>();
            in.take(1);
            in.integer();
            compoundHeader(in, true);
            scratch.clear();
            transcodeTag(in, scratch, 10, true);
            next.emplace(key, name);
        }
        names.swap(next);
        cached = g;
    }
    return names;
}
} // namespace

std::string_view itemName(Context& c, WorldGuard g, int32_t id) {
    auto const& names = itemNames(c, g);
    auto it = names.find(id);
    return it == names.end() ? std::string_view{} : std::string_view{it->second};
}

namespace {
struct PlayerInventory {
    void* supplies{};
    void* container{};
    void const* (*get)(void*, int){};
    int selected{-1};

    bool readSelection(Runtime& rt, void* player) {
        auto const& a = rt.anchors();
        return rt.isOnGameThread() && snapshotField(player, a.playerSuppliesOff, supplies) && isSanePtr(supplies)
            && (!isCodePtrInImage(a.playerGetSuppliesVa, a)
                || reinterpret_cast<void* (*)(void*)>(mc::stripTag(a.playerGetSuppliesVa))(player) == supplies)
            && snapshotField(supplies, a.playerInventorySelectedOff, selected);
    }

    bool resolveContainer(Runtime& rt) {
        auto const& a = rt.anchors();
        uintptr_t vt{};
        if (!core::replay::isValidHotbarSlot(selected)
            || !snapshotField(supplies, a.playerInventoryContainerOff, container)
            || !snapshotField(container, 0, vt) || !isValidVtable(vt, a)
            || mc::stripTag(vt) != mc::stripTag(a.vtableInventory) || a.inventoryGetItemSlot < 0)
            return false;
        get = reinterpret_cast<decltype(get)>(resolveInstanceVtableFn(container, a.inventoryGetItemSlot, 0, a));
        return get != nullptr;
    }

    bool resolve(Runtime& rt, void* player) { return readSelection(rt, player) && resolveContainer(rt); }
};

// Use the active version's empty descriptor and container fields. Never retain a native stack or its network ID.
struct SnapshotItem {
    int16_t id{};
    uint16_t count{}, damage{};
    int32_t blockRuntimeId{};
    std::string extra;

    std::string encode(bool fixedId) const {
        core::format::ByteBuffer wire;
        if (fixedId) appendFixed(wire.mBuffer, id);
        else wire.writeVarInt(id);
        if (id || fixedId) {
            appendFixed(wire.mBuffer, count);
            wire.writeUnsignedVarInt(damage);
            wire.writeBool(false);
            wire.writeVarInt(blockRuntimeId);
            wire.writeString(extra);
        }
        return std::move(wire.mBuffer);
    }
};

SnapshotItem readStack(Context& c, WorldGuard g, Runtime& rt, void const* item) {
    auto const& a = rt.anchors();
    std::array<uint8_t, 0x24> header{};
    if (!snapshotField(item, 0, header)) throw BadUpdate{};
    void* definition{};
    std::memcpy(&definition, header.data() + 8, sizeof(definition));
    if (!header[0x23] || (!definition && !header[0x22])) return {};
    if (definition && !isSanePtr(definition)) throw BadUpdate{};
    if (!mc::persistentItemExtractionReady(rt) || !isCodePtrInImage(a.compoundTagDeletingDtorVa, a)) throw BadUpdate{};
    using Save = McCompoundTagSret (*)(void const*, uint8_t const*);
    constexpr uint8_t clone = 2;
    auto saved = reinterpret_cast<Save>(mc::stripTag(a.itemStackBaseSaveVa))(item, &clone);
    if (!isSanePtr(saved.ptr)) throw BadUpdate{};
    McTagOwner tag(saved.ptr, reinterpret_cast<McDestructor>(mc::stripTag(a.compoundTagDeletingDtorVa)));
    auto bytes = saveCompound(rt, tag.get());
    UpdateReader in{bytes};
    compoundHeader(in, false);
    SnapshotItem result;
    std::string_view name;
    std::string nbt, place, destroy, scratch;
    while (auto type = in.fixed<uint8_t>()) {
        auto key = in.take(in.fixed<uint16_t>());
        if (type == 8 && key == "Name") name = in.take(in.fixed<uint16_t>());
        else if (type == 1 && key == "Count") result.count = in.fixed<uint8_t>();
        else if (type == 2 && key == "Damage") result.damage = in.fixed<uint16_t>();
        else if (type == 10 && key == "tag") transcodeTag(in, nbt, type, false);
        else if (type == 9 && (key == "CanPlaceOn" || key == "CanDestroy")) {
            auto& list = key == "CanPlaceOn" ? place : destroy;
            auto child = in.fixed<uint8_t>();
            auto n = in.fixed<uint32_t>();
            if (n && (child != 8 || n > in.bytes.size() / 2)) throw BadUpdate{};
            appendFixed(list, n);
            while (n--) appendNbtString(list, in.take(in.fixed<uint16_t>()));
        } else {
            scratch.clear();
            transcodeTag(in, scratch, type, false);
        }
    }
    if (name.empty() || !result.count) throw BadUpdate{};
    for (auto const& [id, text] : itemNames(c, g)) {
        if (text == name) {
            result.id = static_cast<int16_t>(id);
            break;
        }
    }
    if (!result.id) throw BadUpdate{};
    if (nbt.empty()) appendFixed(result.extra, uint16_t{});
    else {
        result.extra.assign("\xff\xff\x01\x0a\0\0", 6);
        result.extra += nbt;
    }
    for (auto const* list : {&place, &destroy}) {
        if (list->empty()) appendFixed(result.extra, uint32_t{});
        else result.extra += *list;
    }
    if (name == "minecraft:shield") appendFixed(result.extra, uint64_t{});
    return result;
}
} // namespace

bool validSnapshotPacket(Runtime& rt, uint16_t id, std::string_view payload) {
    ScopedMcSharedPtr packet(rt.createNativePacket(id));
    return isSanePtr(packet.sp.ptr) && rt.readNativePacket(packet.sp.ptr, payload)
        && rt.writeNativePacket(packet.sp.ptr) == payload;
}

// Bedrock 1.26.6x CerealOnly DataItemEntry writes DataItemType both as variant tag and payload field.
bool duplicateDataItemType(Runtime& rt) {
    if (validSnapshotPacket(rt, ids::SetActorData, core::protocol::buildDataItemTypeProbePayload(false))) return false;
    if (validSnapshotPacket(rt, ids::SetActorData, core::protocol::buildDataItemTypeProbePayload(true))) return true;
    throw BadUpdate{};
}

namespace {
std::string spawnPlayerName(ActorState const& actor) {
    return core::protocol::resolveSpawnPlayerName(actor.displayName, actor.uniqueId);
}

template <class T>
struct PlayerDataItem {
    uintptr_t vt;
    uint8_t type;
    uint16_t id;
    T value;
};
} // namespace

// The low flags word travels as metadata key 0. Newer actors store it in a separate component.
std::string playerMetadata(void* raw, std::string_view name, bool duplicateType, bool repairSpawn) {
    struct SynchedData {
        uintptr_t begin, end, capacity;
        uint64_t masks[6];
    } data{};
    auto reader = [](uintptr_t at, size_t n, void* dst) {
        at = mc::stripTag(at);
        return isSanePtr(reinterpret_cast<void const*>(at)) && readProcessMemory(at, n, dst);
    };
    auto probe = platform::android::probeEntityComponentBytes(
        reader, mc::stripTag(reinterpret_cast<uintptr_t>(raw)), fnv1a32("SynchedActorDataComponent"),
        sizeof(data), 0, &data, sizeof(data)
    );
    auto begin = mc::stripTag(data.begin), end = mc::stripTag(data.end), capacity = mc::stripTag(data.capacity);
    if (probe.stage != platform::android::ProbeStage::ok) throw BadUpdate{};
    if ((data.begin || data.end || data.capacity)
        && (!isSanePtr(reinterpret_cast<void const*>(begin)) || !isSanePtr(reinterpret_cast<void const*>(end))
            || !isSanePtr(reinterpret_cast<void const*>(capacity)) || end < begin || capacity < end
            || (end - begin) % sizeof(uintptr_t) || (capacity - begin) % sizeof(uintptr_t)))
        throw BadUpdate{};
    auto const count = (end - begin) / sizeof(uintptr_t);
    enum class Slot { Absent, Present, Unreadable };
    auto readItem = [&](uint16_t key, uint8_t type, auto& item) {
        if (key >= count) return Slot::Absent;
        uintptr_t ptr{};
        if (!reader(begin + key * sizeof(ptr), sizeof(ptr), &ptr)) return Slot::Unreadable;
        if (!ptr) return Slot::Absent;
        if (!reader(ptr, sizeof(item), &item) || item.id != key || item.type != type) return Slot::Unreadable;
        return Slot::Present;
    };
    using core::protocol::LiveNametagState;
    using core::protocol::PlayerNametagMode;
    core::protocol::PlayerNametagInput input;
    input.candidateName         = name;
    input.mode                  = repairSpawn ? PlayerNametagMode::SpawnRepair : PlayerNametagMode::FullSnapshot;
    input.duplicateDataItemType = duplicateType;

    PlayerDataItem<uint64_t> flags{};
    bool haveFlags = readItem(core::protocol::kActorDataKeyFlags, 7, flags) == Slot::Present;
    if (!haveFlags) {
        using FlagWords = std::array<uint64_t, 3>; // ActorDataFlagComponent's 130/131-bit bitset
        auto const flagProbe = platform::android::probeEntityComponentBytes(
            reader, mc::stripTag(raw), fnv1a32("ActorDataFlagComponent"), sizeof(FlagWords), 0,
            &flags.value, sizeof(flags.value)
        );
        haveFlags = flagProbe.stage == platform::android::ProbeStage::ok;
    }
    if (haveFlags) input.existingLowFlags = static_cast<int64_t>(flags.value);
    if (repairSpawn) {
        PlayerDataItem<McLibcxxString> item{};
        auto const slot = readItem(core::protocol::kActorDataKeyNametag, 4, item);
        if (slot == Slot::Absent) {
            input.liveNameState = LiveNametagState::Empty;
        } else if (slot == Slot::Present) {
            auto const liveName = viewMcLibcxxString(&item.value);
            if (liveName.data()) {
                // A long libc++ string still points into the actor, even after copying the item.
                std::array<char, 4096> bytes;
                if (liveName.empty()) input.liveNameState = LiveNametagState::Empty;
                else if (liveName.size() <= bytes.size()
                         && reader(reinterpret_cast<uintptr_t>(liveName.data()), liveName.size(), bytes.data())) {
                    std::string_view const readableLive{bytes.data(), liveName.size()};
                    if (core::protocol::isLegacyPlaybackPlaceholderName(readableLive)) {
                        input.liveNameState = LiveNametagState::Empty;
                    } else if (auto const uid =
                                   probeEnttActorComponent<int64_t>(mc::stripTag(raw), kActorUniqueIdComponentId)) {
                        auto const action = core::replay::planReplayNametagRepair(readableLive, name, *uid);
                        input.liveNameState = action == core::replay::ReplayNametagRepairAction::KeepLive
                            ? LiveNametagState::NonEmpty
                            : LiveNametagState::Empty;
                    } else {
                        // Preserve readable existing names if the actor unique ID cannot be read.
                        input.liveNameState = LiveNametagState::NonEmpty;
                    }
                }
            }
        }
        PlayerDataItem<uint8_t> always{};
        if (readItem(core::protocol::kActorDataKeyNametagAlwaysShow, 0, always) == Slot::Present)
            input.existingAlwaysShow = always.value;
    } else if (count) {
        auto readAir = [&](uint16_t key) {
            PlayerDataItem<int16_t> entry{};
            static_assert(offsetof(PlayerDataItem<int16_t>, value) == 12);
            if (readItem(key, 1, entry) != Slot::Present) throw BadUpdate{};
            return entry.value;
        };
        input.airSupply    = readAir(core::protocol::kActorDataKeyAirSupply);
        input.airSupplyMax = readAir(core::protocol::kActorDataKeyAirSupplyMax);
    }
    return core::protocol::encodePlayerNametagMetadata(input);
}

std::string actorDataPayload(uint64_t runtimeId, std::string_view metadata) {
    return core::protocol::buildPlayerNametagSetActorData(runtimeId, metadata);
}

namespace {
bool fixedItemId(Runtime& rt) {
    ScopedMcSharedPtr equipment(rt.createNativePacket(ids::PlayerEquipment));
    if (!isSanePtr(equipment.sp.ptr)) throw BadUpdate{};
    auto hand = rt.writeNativePacket(equipment.sp.ptr);
    UpdateReader descriptor{hand};
    descriptor.wide();
    if (descriptor.bytes.size() != 4 && descriptor.bytes.size() != 11) throw BadUpdate{};
    return descriptor.bytes.size() == 11;
}

void skipDescriptor(UpdateReader& in, bool fixedId, SnapshotItem* live = nullptr) {
    auto id = fixedId ? in.fixed<int16_t>() : in.integer();
    if (!fixedId && !id) return;
    auto count = in.fixed<uint16_t>();
    auto damage = in.word();
    auto network = in.fixed<uint8_t>();
    if (network > 1) throw BadUpdate{};
    if (network) in.integer();
    auto block = in.integer();
    auto extra = in.take(in.word());
    if (live && core::replay::matchesReplayBlockItem(live->id, id, count, live->damage, damage, live->extra, extra))
        live->blockRuntimeId = block;
}

// ItemStackBase::save has no network block ID. Match the same player's slot and item state;
// the count may have changed since observation. Never copy the session-local stack network ID.
void restoreBlockId(Context& c, WorldGuard g, uint64_t actor, int slot, bool fixedId, std::string_view slotPrefix,
                    SnapshotItem& item) {
    if (!item.id) return;
    std::lock_guard lock(c.mutex);
    auto const& cache = c.observed;
    auto const update = cache.inventory.find(1 + slot);
    auto const full   = cache.inventory.find(0);
    // A slot update shadows the full image even when its descriptor no longer matches.
    auto const source = core::replay::planReplayBlockSource(
        item.id != 0, cache.session == g.sessionId, update != cache.inventory.end(), full != cache.inventory.end()
    );
    if (source == core::replay::ReplayBlockSource::Skip) return;
    if (source == core::replay::ReplayBlockSource::Slot) {
        UpdateReader in{update->second.payload};
        if (in.word() != 0 || in.word() != static_cast<uint32_t>(slot) || in.take(slotPrefix.size()) != slotPrefix)
            throw BadUpdate{};
        skipDescriptor(in, fixedId, &item);
        if (!in.bytes.empty()) throw BadUpdate{};
    } else if (source == core::replay::ReplayBlockSource::FullInventory) {
        UpdateReader in{full->second.payload};
        if (in.word() != 0) throw BadUpdate{};
        if (in.word() > static_cast<uint32_t>(slot)) {
            for (int i = 0; i < slot; ++i) skipDescriptor(in, fixedId);
            skipDescriptor(in, fixedId, &item);
        }
    }
    if (item.blockRuntimeId) return;
    auto hand = cache.equipment.find({ids::PlayerEquipment, actor});
    if (hand == cache.equipment.end()) return;
    UpdateReader in{hand->second.payload};
    bool const sameActor = in.wide() == actor;
    if (in.bytes.size() < 4) return;
    bool const mainInventory = in.bytes.back() == kInventoryContainer;
    bool const selectedSlot  = in.bytes[in.bytes.size() - 2] == slot;
    if (!core::replay::shouldProbeReplayHeldBlock(item.blockRuntimeId != 0, sameActor, mainInventory, selectedSlot))
        return;
    skipDescriptor(in, fixedId, &item);
    if (in.bytes.size() != 3) throw BadUpdate{};
}

std::string inventorySlotPrefix(Runtime& rt, bool fixedId) {
    ScopedMcSharedPtr empty(rt.createNativePacket(50));
    if (!isSanePtr(empty.sp.ptr)) throw BadUpdate{};
    auto body = rt.writeNativePacket(empty.sp.ptr);
    auto air  = SnapshotItem{}.encode(fixedId);
    auto tryParse = [&](bool fixedContainerByte) -> std::optional<std::string> {
        try {
            UpdateReader in{body};
            if (fixedContainerByte) (void)in.fixed<uint8_t>();
            else (void)in.word(); // container
            (void)in.word();      // slot
            if (!in.bytes.ends_with(air)) return std::nullopt;
            in.bytes.remove_suffix(air.size());
            std::string prefix(in.bytes);
            std::string probe{char(0), char(0)};
            probe.append(prefix);
            probe.append(air);
            if (!validSnapshotPacket(rt, 50, probe)) return std::nullopt;
            return prefix;
        } catch (BadUpdate const&) {
            return std::nullopt;
        }
    };
    if (auto prefix = tryParse(false)) return *prefix;
    if (auto prefix = tryParse(true)) return *prefix;
    throw BadUpdate{};
}

Packet mainHandPacket(Runtime& rt, uint64_t runtimeId, int slot, std::string_view descriptor) {
    core::format::ByteBuffer wire;
    wire.writeUnsignedVarInt64(runtimeId);
    wire.mBuffer.append(descriptor);
    wire.writeByte(static_cast<uint8_t>(slot));
    wire.writeByte(static_cast<uint8_t>(slot));
    wire.writeByte(kInventoryContainer);
    if (!validSnapshotPacket(rt, ids::PlayerEquipment, wire.mBuffer)) throw BadUpdate{};
    return {ids::PlayerEquipment, std::move(wire.mBuffer)};
}

Packet offhandPacket(Runtime& rt, uint64_t runtimeId, std::string_view descriptor) {
    core::format::ByteBuffer wire;
    wire.writeUnsignedVarInt64(runtimeId);
    wire.mBuffer.append(descriptor);
    wire.writeByte(0);
    wire.writeByte(0);
    wire.writeByte(kOffhandContainer);
    if (!validSnapshotPacket(rt, ids::PlayerEquipment, wire.mBuffer)) throw BadUpdate{};
    return {ids::PlayerEquipment, std::move(wire.mBuffer)};
}

struct ActorOffhandGetter {
    uintptr_t setOffhandVa{};
    uintptr_t getHandContainerVa{};
    int32_t   ctxOff{-1};
    int32_t   getItemOff{-1};
    bool      valid{};
};

// Derive Actor::getOffhandSlot dynamically from Actor::setOffhandSlot:
//   mov w2, #1; b <combinedHandSetter>
// Inside <combinedHandSetter>:
//   add x0, <actor>, #ctxOff; bl <getHandContainer>; ldr xV, [x0]; ldr xF, [xV, #getItemOff]; mov w1, <hand>; blr xF
ActorOffhandGetter resolveActorOffhandGetter(
    uintptr_t setOffhandVa, platform::android::AndroidGameAnchors const& a
) {
    uintptr_t const entry = mc::stripTag(setOffhandVa);
    if (a.inventoryGetItemSlot < 0 || !isCodePtrInImage(entry, a) || (entry % alignof(uint32_t)) != 0) return {};

    static std::mutex          cacheMutex;
    static ActorOffhandGetter  cached{};
    std::lock_guard            lock(cacheMutex);
    if (cached.setOffhandVa == entry) return cached;

    ActorOffhandGetter result{};
    result.setOffhandVa = entry;
    auto const commit = [&] {
        cached = result;
        return cached;
    };
    auto const readInsns = [&](uintptr_t addr, uint32_t* out, size_t maxCount) -> size_t {
        uintptr_t const clean = mc::stripTag(addr);
        if (!isCodePtrInImage(clean, a) || (clean % alignof(uint32_t)) != 0) return 0;
        size_t avail = maxCount;
        if (a.textStart != 0 && a.textEnd > a.textStart) {
            uintptr_t const end = mc::stripTag(a.textEnd);
            if (clean >= end) return 0;
            avail = std::min(avail, static_cast<size_t>((end - clean) / sizeof(uint32_t)));
        }
        return avail && readProcessMemory(clean, avail * sizeof(uint32_t), out) ? avail : 0;
    };

    uint32_t stub[2]{};
    if (readInsns(entry, stub, 2) != 2) return commit();
    if (platform::android::anchors_detail::decMovWImm1(stub[0]) != 2u) return commit();
    auto const tail = platform::android::anchors_detail::decBBl(stub[1], entry + sizeof(uint32_t));
    if (!tail || tail->isBl || !isCodePtrInImage(tail->target, a)) return commit();

    uintptr_t target = mc::stripTag(tail->target);
    for (int hop = 0; hop < 2; ++hop) {
        uint32_t first{};
        if (readInsns(target, &first, 1) != 1) return commit();
        auto const hopB = platform::android::anchors_detail::decBBl(first, target);
        if (!hopB || hopB->isBl) break;
        if (!isCodePtrInImage(hopB->target, a)) return commit();
        target = mc::stripTag(hopB->target);
    }

    uint32_t     code[32]{};
    size_t const n = readInsns(target, code, std::size(code));
    if (n < 5) return commit();

    uint32_t               actorMask   = 1u << 0;
    uint32_t               handArgMask = 1u << 2;
    std::optional<int32_t> x0CtxOff;
    bool                   x1Written   = false;
    auto const clearReg = [&](uint8_t reg) {
        if (reg < 31u) {
            actorMask   &= ~(1u << reg);
            handArgMask &= ~(1u << reg);
            if (reg == 0u) x0CtxOff.reset();
            if (reg == 1u) x1Written = true;
        }
    };
    auto const isLdpGp = [](uint32_t insn) -> bool {
        return (insn & 0x3C400000u) == 0x28400000u;
    };
    auto const writebackReg = [](uint32_t insn) -> std::optional<uint8_t> {
        if ((insn & 0x3C400000u) == 0x28000000u || (insn & 0x3C400000u) == 0x28400000u) {
            if ((insn & 0x00800000u) != 0u) return static_cast<uint8_t>((insn >> 5) & 0x1Fu);
            return std::nullopt;
        }
        if ((insn & 0x3F000000u) == 0x38000000u && (insn & 0x00200400u) == 0x00000400u) {
            return static_cast<uint8_t>((insn >> 5) & 0x1Fu);
        }
        return std::nullopt;
    };
    auto const writesNoGpReg = [](uint32_t insn) -> bool {
        if ((insn & 0xFFFFE000u) == 0xD5032000u) return true; // hints, barriers, paciasp, bti
        if ((insn & 0x7C000000u) == 0x14000000u) return true; // b, bl
        if ((insn & 0xFF000000u) == 0x54000000u) return true; // b.cond
        if ((insn & 0x7E000000u) == 0x34000000u) return true; // cbz, cbnz
        if ((insn & 0x7E000000u) == 0x36000000u) return true; // tbz, tbnz
        if ((insn & 0xFE000000u) == 0xD6000000u) return true; // br, blr, ret
        if ((insn & 0x3C400000u) == 0x28000000u) return true; // stp/stnp (GP)
        if ((insn & 0x3FC00000u) == 0x39000000u) return true; // str/strb/strh unsigned imm (GP)
        if ((insn & 0x3FC00000u) == 0x38000000u) return true; // str/strb/strh/stur unscaled/pre/post/reg (GP)
        if ((insn & 0x0E000000u) == 0x0C000000u) return true; // SIMD/FP loads & stores (V=1)
        return false;
    };

    for (size_t i = 0; i < n; ++i) {
        uint32_t const  w  = code[i];
        uintptr_t const pc = target + i * sizeof(uint32_t);
        if (w == platform::android::anchors_detail::kInsnRet) break;
        if (auto const mv = platform::android::anchors_detail::decMovXReg(w)) {
            if (mv->dst < 31u) {
                bool const isActor = mv->src < 31u && (actorMask & (1u << mv->src));
                bool const isHand  = mv->src < 31u && (handArgMask & (1u << mv->src));
                actorMask          = (actorMask & ~(1u << mv->dst)) | (isActor ? (1u << mv->dst) : 0u);
                handArgMask        = (handArgMask & ~(1u << mv->dst)) | (isHand ? (1u << mv->dst) : 0u);
                if (mv->dst == 0u) x0CtxOff.reset();
                if (mv->dst == 1u) x1Written = true;
            }
            continue;
        }
        if (auto const mv = platform::android::anchors_detail::decMovWReg(w)) {
            if (mv->dst < 31u) {
                bool const isHand = mv->src < 31u && (handArgMask & (1u << mv->src));
                actorMask        &= ~(1u << mv->dst);
                handArgMask       = (handArgMask & ~(1u << mv->dst)) | (isHand ? (1u << mv->dst) : 0u);
                if (mv->dst == 0u) x0CtxOff.reset();
                if (mv->dst == 1u) x1Written = true;
            }
            continue;
        }
        if (auto const add = platform::android::anchors_detail::decAddXUimm(w)) {
            if (add->rd == 0u && add->rn < 31u && (actorMask & (1u << add->rn)) && add->imm > 0 && add->imm <= 0x100
                && (add->imm % static_cast<int32_t>(sizeof(void*))) == 0) {
                x0CtxOff  = add->imm;
                actorMask &= ~(1u << 0);
            } else {
                clearReg(add->rd);
            }
            continue;
        }
        if (auto const sub = platform::android::anchors_detail::decSubXUimm(w)) {
            clearReg(sub->rd);
            continue;
        }
        if (auto const ldr = platform::android::anchors_detail::decLdrXUimm(w)) {
            clearReg(ldr->rt);
            continue;
        }
        if (auto const ldrW = platform::android::anchors_detail::decLdrWUimm(w)) {
            clearReg(ldrW->rt);
            continue;
        }
        if (isLdpGp(w)) {
            clearReg(static_cast<uint8_t>(w & 0x1Fu));
            clearReg(static_cast<uint8_t>((w >> 10) & 0x1Fu));
            if (auto const wb = writebackReg(w)) clearReg(*wb);
            continue;
        }
        if (auto const br = platform::android::anchors_detail::decBBl(w, pc)) {
            if (!br->isBl) break;
            if (x0CtxOff && !x1Written && isCodePtrInImage(br->target, a)) {
                std::optional<uint8_t> vtReg;
                std::optional<uint8_t> fnReg;
                int32_t                getItemOff = -1;
                bool                   sawSlotArg = false;
                auto const clobbersInner = [&](uint8_t reg) -> bool {
                    if (reg >= 31u) return false;
                    if (!vtReg && reg == 0u) return true;
                    if (sawSlotArg && reg == 1u) return true;
                    if ((vtReg && reg == *vtReg) || (fnReg && reg == *fnReg)) return true;
                    return false;
                };
                size_t const           end        = std::min(n, i + 9);
                for (size_t j = i + 1; j < end; ++j) {
                    uint32_t const  nw  = code[j];
                    uintptr_t const npc = target + j * sizeof(uint32_t);
                    if (nw == platform::android::anchors_detail::kInsnRet
                        || platform::android::anchors_detail::decBBl(nw, npc))
                        break;
                    if (auto const cbz = platform::android::anchors_detail::decCbzX(nw, npc)) {
                        if (cbz->reg != 0u) break;
                        continue;
                    }
                    if (auto const ldr = platform::android::anchors_detail::decLdrXUimm(nw)) {
                        if (!vtReg && ldr->rn == 0u && ldr->off == 0 && ldr->rt != 0u && ldr->rt < 31u) {
                            vtReg = ldr->rt;
                            continue;
                        }
                        if (vtReg && !fnReg && ldr->rn == *vtReg && ldr->off > 0 && ldr->off <= 0x200
                            && (ldr->off % static_cast<int32_t>(sizeof(uintptr_t))) == 0 && ldr->rt < 31u) {
                            fnReg      = ldr->rt;
                            getItemOff = ldr->off;
                            continue;
                        }
                        if (clobbersInner(ldr->rt)) break;
                        if (ldr->rt < 31u) handArgMask &= ~(1u << ldr->rt);
                        continue;
                    }
                    if (auto const mv = platform::android::anchors_detail::decMovWReg(nw)) {
                        if (mv->dst == 1u) {
                            if (sawSlotArg || mv->src >= 31u || !(handArgMask & (1u << mv->src))) break;
                            sawSlotArg = true;
                            continue;
                        }
                        if (clobbersInner(mv->dst)) break;
                        if (mv->dst < 31u) {
                            bool const isHand = mv->src < 31u && (handArgMask & (1u << mv->src));
                            handArgMask = (handArgMask & ~(1u << mv->dst)) | (isHand ? (1u << mv->dst) : 0u);
                        }
                        continue;
                    }
                    if (auto const call = platform::android::anchors_detail::decBrBlr(nw)) {
                        bool const slotMatches = getItemOff
                            == static_cast<int64_t>(a.inventoryGetItemSlot)
                                   * static_cast<int64_t>(sizeof(uintptr_t));
                        if (call->isBlr && fnReg && call->rn == *fnReg && sawSlotArg && slotMatches) {
                            result.getHandContainerVa = mc::stripTag(br->target);
                            result.ctxOff             = *x0CtxOff;
                            result.getItemOff         = getItemOff;
                            result.valid              = true;
                            return commit();
                        }
                        break;
                    }
                    if (isLdpGp(nw)) {
                        auto const rt1 = static_cast<uint8_t>(nw & 0x1Fu);
                        auto const rt2 = static_cast<uint8_t>((nw >> 10) & 0x1Fu);
                        auto const wb  = writebackReg(nw);
                        if (clobbersInner(rt1) || clobbersInner(rt2) || (wb && clobbersInner(*wb))) break;
                        if (rt1 < 31u) handArgMask &= ~(1u << rt1);
                        if (rt2 < 31u) handArgMask &= ~(1u << rt2);
                        if (wb && *wb < 31u) handArgMask &= ~(1u << *wb);
                        continue;
                    }
                    if (auto const wb = writebackReg(nw)) {
                        if (clobbersInner(*wb)) break;
                        if (*wb < 31u) handArgMask &= ~(1u << *wb);
                    }
                    if (!writesNoGpReg(nw)) {
                        auto const rd = static_cast<uint8_t>(nw & 0x1Fu);
                        if (clobbersInner(rd)) break;
                        if (rd < 31u) handArgMask &= ~(1u << rd);
                    }
                }
            }
            x0CtxOff.reset();
            x1Written    = false;
            actorMask   &= ~0x4007FFFFu;
            handArgMask &= ~0x4007FFFFu;
            continue;
        }
        if (auto const br = platform::android::anchors_detail::decBrBlr(w); br && br->isBlr) {
            x0CtxOff.reset();
            x1Written    = false;
            actorMask   &= ~0x4007FFFFu;
            handArgMask &= ~0x4007FFFFu;
            continue;
        }
        if (auto const wb = writebackReg(w)) clearReg(*wb);
        if (!writesNoGpReg(w)) clearReg(static_cast<uint8_t>(w & 0x1Fu));
    }
    return commit();
}

void const* readActorOffhandSlotItem(void* actor, platform::android::AndroidGameAnchors const& a) {
    if (!isSanePtr(actor) || a.inventoryGetItemSlot < 0 || !isCodePtrInImage(a.actorSetOffhandSlotVa, a))
        return nullptr;
    auto const getter = resolveActorOffhandGetter(a.actorSetOffhandSlotVa, a);
    if (!getter.valid || getter.ctxOff <= 0 || getter.getItemOff <= 0) return nullptr;
    auto* const ctx = static_cast<uint8_t*>(actor) + getter.ctxOff;
    if (!isSanePtr(ctx)) return nullptr;
    using GetHandContainerFn = void* (*)(void const*);
    auto* const container = reinterpret_cast<GetHandContainerFn>(mc::stripTag(getter.getHandContainerVa))(ctx);
    if (!isSanePtr(container)) return nullptr;
    uintptr_t vt{};
    if (!readProcessMemory(mc::stripTag(container), sizeof(vt), &vt)
        || !isSanePtr(reinterpret_cast<void const*>(vt)) || !isValidVtable(vt, a))
        return nullptr;
    uintptr_t getItemFn{};
    if (!readProcessMemory(
            mc::stripTag(vt) + static_cast<size_t>(getter.getItemOff), sizeof(getItemFn), &getItemFn
        )
        || !isSanePtr(reinterpret_cast<void const*>(getItemFn)) || !isCodePtrInImage(getItemFn, a))
        return nullptr;
    using GetItemFn = void const* (*)(void const*, int);
    auto const* const item = reinterpret_cast<GetItemFn>(mc::stripTag(getItemFn))(container, 1);
    return isSanePtr(item) ? item : nullptr;
}

bool captureLocalMainHand(
    Context&                   c,
    WorldGuard                 g,
    Runtime&                   rt,
    void*                      raw,
    uint64_t                   runtimeId,
    ActorCaptureOptions const& options,
    ActorCaptureBatch&         batch
) try {
    PlayerInventory inventory;
    if (!inventory.readSelection(rt, raw)) return false;
    int const slot = inventory.selected;
    if (!core::recording::needsLocalMainHand(options.previousLocalSlot, slot)) return true;
    if (!inventory.resolveContainer(rt)) return false;
    auto       item    = readStack(c, g, rt, inventory.get(inventory.container, slot));
    bool const fixedId = fixedItemId(rt);
    if (item.id) restoreBlockId(c, g, runtimeId, slot, fixedId, inventorySlotPrefix(rt, fixedId), item);
    batch.localMainHand = mainHandPacket(rt, runtimeId, slot, item.encode(fixedId));
    return true;
} catch (BadUpdate const&) {
    return false;
}

core::protocol::MinimalAddPlayerSpec playerSpec(Runtime& rt, WorldGuard g, void* raw, ActorState const& actor) {
    core::protocol::MinimalAddPlayerSpec spec;
    spec.uniqueId = actor.uniqueId;
    spec.runtimeId = actor.runtimeId;
    spec.name = spawnPlayerName(actor);
    auto const& a = rt.anchors();
    // snapshotActor has already matched both actor IDs in this session. Remote players own their UUID.
    if (auto uuid = playerUuid(raw, a)) {
        spec.uuid = *uuid;
    } else {
        auto local = rt.readLocalIdentity();
        if (local.worldSessionId != g.sessionId || local.uniqueId != actor.uniqueId || local.runtimeId != actor.runtimeId
            || !local.uuid || !core::protocol::isNonZeroUuid(*local.uuid)) throw BadUpdate{};
        spec.uuid = *local.uuid;
    }
    spec.x = actor.position.x;
    spec.y = actor.position.y - core::camera::kPlayerEyeHeight;
    spec.z = actor.position.z;
    spec.pitch = actor.pitch;
    spec.yaw = actor.yaw;
    spec.headYaw = actor.headYaw;
    int const rawGameType = isCodePtrInImage(a.playerGetGameTypeVa, a)
        ? reinterpret_cast<int (*)(void*)>(mc::stripTag(a.playerGetGameTypeVa))(raw) : -1;
    spec.gameType = core::protocol::resolvePlayerGameType(rawGameType, levelDefaultGameType());
    return spec;
}
} // namespace

bool syncSpawn(Context& c, WorldGuard g, Runtime& rt, void* raw, ActorState& actor) try {
    bool const synthesize = core::replay::shouldSynthesizeReplayPlayer(
        actor.isPlayer, actor.spawnPacket && actor.spawnPacket->packetId == ids::AddPlayer
    );
    bool coreFallback = false;
    core::protocol::MinimalAddPlayerSpec spec;
    if (synthesize) {
        spec = playerSpec(rt, g, raw, actor);
        auto payload = platform::android::AndroidNativePacketCodec{}.encodeMinimalAddPlayer(spec);
        bool const nativeEmpty = payload.empty();
        if (nativeEmpty) payload = core::protocol::encodeMinimalAddPlayer(spec);
        auto const encoding = core::replay::planReplaySpawnEncoding(nativeEmpty, payload.empty());
        if (encoding == core::replay::ReplaySpawnEncoding::Failed) return false;
        coreFallback = encoding == core::replay::ReplaySpawnEncoding::Core;
        actor.spawnPacket = Packet{ids::AddPlayer, std::move(payload)};
    }
    if (!actor.spawnPacket) return true;
    auto& [id, body] = *actor.spawnPacket;
    if (id != ids::AddActor && id != ids::AddPlayer && id != ids::AddItemActor) return true;
    void* state{};
    StateVectorData live{};
    if (!snapshotField(raw, rt.anchors().actorStateVectorOff, state) || !snapshotField(state, 0, live)) return false;
    auto v = live.posDelta;
    if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return false;
    UpdateReader in{body};
    if (id == ids::AddPlayer) {
        in.take(16);
        in.take(in.word());
    } else in.wide();
    if (in.wide() != actor.runtimeId) return false;
    if (id == ids::AddItemActor) skipDescriptor(in, fixedItemId(rt));
    else in.take(in.word()); // actor identifier or player platform ID
    auto pos = actor.position;
    if (id == ids::AddPlayer) pos.y -= core::camera::kPlayerEyeHeight;
    float values[]{pos.x, pos.y, pos.z, v.x, v.y, v.z, actor.pitch, actor.yaw, actor.headYaw, actor.bodyYaw.value_or(actor.yaw)};
    size_t count = id == ids::AddItemActor ? 6 : id == ids::AddPlayer ? 9 : 10;
    auto offset = body.size() - in.bytes.size();
    in.take(count * sizeof(float));
    std::memcpy(body.data() + offset, values, count * sizeof(float));
    if (!synthesize) return true;
    auto heldOffset = body.size() - in.bytes.size();
    bool fixedId = fixedItemId(rt);
    // The core encoder always writes an eight-byte air item. Parse its source layout before replacing it.
    skipDescriptor(in, coreFallback || fixedId);
    auto heldSize = body.size() - in.bytes.size() - heldOffset;
    auto const gameType = in.integer();
    if (!core::protocol::isExplicitPlayerGameType(gameType) || gameType != spec.gameType) {
        log::warn(c, "Encoded AddPlayer game type mismatch: expected={} actual={}", spec.gameType, gameType);
    }
    auto metadataOffset = body.size() - in.bytes.size();
    bool replaceMetadata = !in.word();
    PlayerInventory inventory;
    SnapshotItem item;
    auto const vt = mc::stripTag(readField<uintptr_t>(raw, 0));
    bool const remote = vt && vt == mc::stripTag(rt.anchors().vtableRemotePlayer);
    auto const held = core::replay::planReplaySpawnHeld(remote, inventory.resolve(rt, raw));
    if (held == core::replay::ReplayHeldSource::Failed) return false;
    // A remote actor may only have replicated equipment, without a local inventory container.
    if (held != core::replay::ReplayHeldSource::Air) {
        item = readStack(c, g, rt, inventory.get(inventory.container, inventory.selected));
        if (item.id && held == core::replay::ReplayHeldSource::LiveLocal)
            restoreBlockId(c, g, actor.runtimeId, inventory.selected, fixedId, inventorySlotPrefix(rt, fixedId), item);
    }
    auto encodedHeld = item.encode(fixedId);
    if (!replaceMetadata) {
        body.replace(heldOffset, heldSize, encodedHeld);
        return validSnapshotPacket(rt, id, body);
    }
    auto baseBody = body;
    for (bool dup : {false, true}) {
        auto candidate = baseBody;
        candidate.replace(metadataOffset, 1, playerMetadata(raw, spec.name, dup));
        candidate.replace(heldOffset, heldSize, encodedHeld);
        if (validSnapshotPacket(rt, id, candidate)) {
            body = std::move(candidate);
            return true;
        }
    }
    return false;
} catch (BadUpdate const&) {
    return false;
}

bool appendLiveHud(
    Context&             c,
    WorldGuard           g,
    Runtime&             rt,
    void*                raw,
    ActorState const&    actor,
    std::vector<Packet>& out,
    std::string*         failStep
) {
    auto const runtimeId = actor.runtimeId;
    std::string step = "inventory.resolve";
    try {
    constexpr uint16_t slotId = 50, hotbarId = 48;
    auto               setFail = [&](std::string msg) {
        if (failStep) *failStep = std::move(msg);
        return false;
    };
    PlayerInventory inventory;
    if (!inventory.resolve(rt, raw)) return setFail("inventory.resolve");
    step          = "fixedItemId";
    bool fixedId  = fixedItemId(rt);
    step          = "inventorySlotPrefix";
    auto prefix   = inventorySlotPrefix(rt, fixedId);
    auto local    = rt.readLocalIdentity();
    bool const localInventory = local.worldSessionId == g.sessionId && local.runtimeId == runtimeId;
    // If only equipment packets were observed, copy their descriptors into the corresponding HUD
    // containers. Explicit inventory observations take priority over equipment of unknown age.
    auto slotPacket = [&](int container, int slot, std::string_view item) {
        std::string payload{static_cast<char>(container), static_cast<char>(slot)};
        payload.append(prefix);
        payload.append(item);
        if (!validSnapshotPacket(rt, slotId, payload)) {
            step = "slotPacket(container=" + std::to_string(container) + ",slot=" + std::to_string(slot)
                 + ",size=" + std::to_string(payload.size()) + ")";
            throw BadUpdate{};
        }
        return Packet{slotId, std::move(payload)};
    };
    auto observed = [&](int container, int slot) {
        return std::any_of(out.begin(), out.end(), [&](Packet const& p) {
            if (p.packetId != 49 && p.packetId != slotId) return false;
            UpdateReader r{p.payload};
            return r.word() == static_cast<uint32_t>(container)
                && (p.packetId == 49 || r.word() == static_cast<uint32_t>(slot));
        });
    };
    bool hasArmorPacket   = false;
    bool hasOffhandPacket = false;
    auto appendEquipmentSlots = [&] {
        std::vector<Packet> equipmentSlots;
        for (auto const& packet : out) {
            bool const armor = packet.packetId == ids::MobArmorEquipment;
            if (!armor && packet.packetId != ids::PlayerEquipment) continue;
            step = "equipmentSlot";
            UpdateReader r{packet.payload};
            bool const sameActor = r.wide() == runtimeId;
            bool const offhand = !armor && r.bytes.size() >= 4 && r.bytes.back() == kOffhandContainer;
            if (!core::replay::shouldFillReplayHudSlot(sameActor, armor, offhand, false)) continue;
            if (armor) hasArmorPacket = true;
            if (offhand) hasOffhandPacket = true;
            int const container = armor ? kArmorContainer : kOffhandContainer;
            for (int i = 0; i < (armor ? core::replay::kArmorSlotCount : 1); ++i) {
                auto start = r.bytes;
                skipDescriptor(r, fixedId);
                if (!armor && r.bytes.size() != 3) {
                    return setFail(
                        "equipmentSlot(container=" + std::to_string(container) + ",slot=" + std::to_string(i)
                        + ",remaining=" + std::to_string(r.bytes.size()) + ")"
                    );
                }
                if (core::replay::shouldFillReplayHudSlot(sameActor, armor, offhand, observed(container, i)))
                    equipmentSlots.push_back(slotPacket(container, i, start.substr(0, start.size() - r.bytes.size())));
            }
        }
        for (auto& slot : equipmentSlots) out.push_back(std::move(slot));
        return true;
    };
    auto appendLiveArmor = [&](ReplayHudStage stage) {
        uint8_t covered{};
        if (hasArmorPacket) {
            for (int slot = 0; slot < core::replay::kArmorSlotCount; ++slot) {
                if (!observed(kArmorContainer, slot)) break;
                covered |= 1u << slot;
            }
        }
        bool const preferLive = localInventory;
        if (!preferLive && !core::replay::planReplayArmor(hasArmorPacket, covered, 0).readLive) return;
        try {
            std::array<std::string, 5> armorDescriptors;
            uint8_t valid{};
            for (int slot = 0; slot < 5; ++slot) {
                auto const* armorPtr = mc::readActorArmorSlotItem(raw, slot, rt.anchors());
                if (!armorPtr) continue;
                auto armorItem = readStack(c, g, rt, armorPtr);
                armorDescriptors[static_cast<size_t>(slot)] = armorItem.encode(fixedId);
                valid |= 1u << slot;
            }
            if (preferLive) {
                // Build all live slots and equipment before touching out so a BadUpdate keeps observed fallbacks intact.
                constexpr uint8_t allArmorMask = static_cast<uint8_t>((1u << core::replay::kArmorSlotCount) - 1u);
                uint8_t           liveSlotMask{};
                std::vector<Packet> liveSlots;
                liveSlots.reserve(core::replay::kArmorSlotCount);
                for (int slot = 0; slot < core::replay::kArmorSlotCount; ++slot) {
                    auto const bit = static_cast<uint8_t>(1u << slot);
                    if (valid & bit) {
                        liveSlots.push_back(
                            slotPacket(kArmorContainer, slot, armorDescriptors[static_cast<size_t>(slot)])
                        );
                        liveSlotMask |= bit;
                    }
                }
                bool const            allArmorLive = (liveSlotMask & allArmorMask) == allArmorMask;
                auto const            armor        = core::replay::planReplayArmor(false, 0, valid);
                std::optional<Packet> armorEquipPkt;
                if (armor.emitEquipment) {
                    // Slot 4 (Body) is unused on players; encode an empty descriptor if absent.
                    if (armor.airBody) armorDescriptors[4] = SnapshotItem{}.encode(fixedId);
                    core::format::ByteBuffer armorWire;
                    armorWire.writeUnsignedVarInt64(runtimeId);
                    for (auto const& descriptor : armorDescriptors) armorWire.mBuffer.append(descriptor);
                    if (validSnapshotPacket(rt, ids::MobArmorEquipment, armorWire.mBuffer)) {
                        armorEquipPkt = Packet{ids::MobArmorEquipment, std::move(armorWire.mBuffer)};
                    } else {
                        playback::log::warn(
                            c,
                            "appendLiveHud skipped MobArmorEquipment (validation failed, size={}, fixedId={})",
                            armorWire.mBuffer.size(),
                            fixedId ? 1 : 0
                        );
                    }
                }
                std::erase_if(out, [&](Packet const& existing) {
                    try {
                        if (existing.packetId == 49 && allArmorLive) {
                            UpdateReader r{existing.payload};
                            return r.word() == static_cast<uint32_t>(kArmorContainer);
                        }
                        if (existing.packetId == slotId && liveSlotMask != 0u) {
                            UpdateReader r{existing.payload};
                            auto const   cid  = r.word();
                            auto const   slot = r.word();
                            return cid == static_cast<uint32_t>(kArmorContainer)
                                && slot < static_cast<uint32_t>(core::replay::kArmorSlotCount)
                                && (liveSlotMask & (1u << slot)) != 0u;
                        }
                        if (existing.packetId == ids::MobArmorEquipment && armorEquipPkt) {
                            UpdateReader r{existing.payload};
                            return r.wide() == runtimeId;
                        }
                    } catch (BadUpdate const&) {
                    }
                    return false;
                });
                for (auto& pkt : liveSlots) out.push_back(std::move(pkt));
                if (armorEquipPkt) out.push_back(std::move(*armorEquipPkt));
            } else {
                // Probe only readable slots, preserving partial output if a later observation is malformed.
                for (int slot = 0; slot < core::replay::kArmorSlotCount; ++slot) {
                    auto const bit = 1u << slot;
                    if ((valid & bit) && observed(kArmorContainer, slot)) covered |= bit;
                    if (core::replay::planReplayArmor(hasArmorPacket, covered, valid).fillMask & bit)
                        out.push_back(slotPacket(kArmorContainer, slot, armorDescriptors[static_cast<size_t>(slot)]));
                }
                auto const armor = core::replay::planReplayArmor(hasArmorPacket, covered, valid);
                if (armor.emitEquipment) {
                    // Slot 4 (Body) is unused on players; encode an empty descriptor if absent.
                    if (armor.airBody) armorDescriptors[4] = SnapshotItem{}.encode(fixedId);
                    core::format::ByteBuffer armorWire;
                    armorWire.writeUnsignedVarInt64(runtimeId);
                    for (auto const& descriptor : armorDescriptors) armorWire.mBuffer.append(descriptor);
                    if (validSnapshotPacket(rt, ids::MobArmorEquipment, armorWire.mBuffer)) {
                        out.push_back({ids::MobArmorEquipment, std::move(armorWire.mBuffer)});
                    } else {
                        playback::log::warn(
                            c,
                            "appendLiveHud skipped MobArmorEquipment (validation failed, size={}, fixedId={})",
                            armorWire.mBuffer.size(),
                            fixedId ? 1 : 0
                        );
                    }
                }
            }
        } catch (BadUpdate const&) {
            if (!core::replay::canSkipReplayHudFailure(stage)) throw;
            playback::log::warn(c, "appendLiveHud skipped live armor snapshot (BadUpdate)");
        }
    };
    auto appendLiveOffhand = [&](ReplayHudStage stage, bool preferLive) {
        bool const needSlot  = preferLive || !observed(kOffhandContainer, 0);
        bool const needEquip = preferLive || !hasOffhandPacket;
        if (!needSlot && !needEquip) return;
        auto const* offhandPtr = readActorOffhandSlotItem(raw, rt.anchors());
        if (!offhandPtr) return;
        try {
            auto const offhandItem = readStack(c, g, rt, offhandPtr);
            auto const descriptor  = offhandItem.encode(fixedId);
            // Build and validate before touching out so a BadUpdate keeps observed fallbacks intact.
            std::optional<Packet> slotPkt;
            std::optional<Packet> equipPkt;
            if (needSlot) slotPkt = slotPacket(kOffhandContainer, 0, descriptor);
            if (needEquip) equipPkt = offhandPacket(rt, runtimeId, descriptor);
            if (preferLive) {
                std::erase_if(out, [&](Packet const& existing) {
                    try {
                        if (existing.packetId == 49 && slotPkt) {
                            UpdateReader r{existing.payload};
                            return r.word() == static_cast<uint32_t>(kOffhandContainer);
                        }
                        if (existing.packetId == slotId && slotPkt) {
                            UpdateReader r{existing.payload};
                            return r.word() == static_cast<uint32_t>(kOffhandContainer) && r.word() == 0u;
                        }
                        if (existing.packetId == ids::PlayerEquipment && equipPkt) {
                            UpdateReader r{existing.payload};
                            return r.wide() == runtimeId && r.bytes.size() >= 4
                                && r.bytes.back() == kOffhandContainer;
                        }
                    } catch (BadUpdate const&) {
                    }
                    return false;
                });
            }
            if (slotPkt) out.push_back(std::move(*slotPkt));
            if (equipPkt) out.push_back(std::move(*equipPkt));
        } catch (BadUpdate const&) {
            if (!core::replay::canSkipReplayHudFailure(stage)) throw;
            playback::log::warn(c, "appendLiveHud skipped live offhand snapshot (BadUpdate)");
        }
    };
    auto appendMetadata = [&] {
        step          = "duplicateDataItemType";
        bool dupType  = duplicateDataItemType(rt);
        step          = "playerMetadata";
        auto metadata = playerMetadata(raw, actor.displayName, dupType);
        if (!metadata.front()) return true;
        step = "setActorData";
        auto wire = actorDataPayload(runtimeId, metadata);
        if (!validSnapshotPacket(rt, ids::SetActorData, wire)) {
            auto hex32 = [](std::string_view s) {
                static constexpr char kHex[] = "0123456789abcdef";
                size_t const n = std::min<size_t>(s.size(), 32);
                std::string h;
                h.reserve(n * 2);
                for (size_t i = 0; i < n; ++i) {
                    auto b = static_cast<unsigned char>(s[i]);
                    h.push_back(kHex[b >> 4]);
                    h.push_back(kHex[b & 0x0f]);
                }
                return h;
            };
            ScopedMcSharedPtr emptyPkt(rt.createNativePacket(ids::SetActorData));
            std::string emptyHex = isSanePtr(emptyPkt.sp.ptr) ? hex32(rt.writeNativePacket(emptyPkt.sp.ptr)) : "";
            std::string wireHex  = hex32(wire);
            ScopedMcSharedPtr probePkt(rt.createNativePacket(ids::SetActorData));
            bool readOk = isSanePtr(probePkt.sp.ptr) && rt.readNativePacket(probePkt.sp.ptr, wire);
            std::string rtHex = readOk ? hex32(rt.writeNativePacket(probePkt.sp.ptr)) : "";
            return setFail("setActorData(empty=" + emptyHex + ",wire=" + wireHex + ",readOk=" + (readOk ? "1" : "0") + ",rt=" + rtHex + ")");
        }
        out.push_back({ids::SetActorData, std::move(wire)});
        return true;
    };
    std::string selectedItem;
    for (auto stage : kLiveHud) {
        switch (stage) {
        case ReplayHudStage::EquipmentSlots:
            if (!appendEquipmentSlots()) return false;
            break;
        case ReplayHudStage::LiveArmor:
            appendLiveArmor(stage);
            appendLiveOffhand(stage, localInventory);
            break;
        case ReplayHudStage::Inventory:
            for (int slot = 0; slot < core::replay::kInventorySlotCount; ++slot) {
                step      = "readStack(slot=" + std::to_string(slot) + ")";
                auto item = readStack(c, g, rt, inventory.get(inventory.container, slot));
                if (localInventory) restoreBlockId(c, g, runtimeId, slot, fixedId, prefix, item);
                auto descriptor = item.encode(fixedId);
                out.push_back(slotPacket(kInventoryContainer, slot, descriptor));
                if (slot == inventory.selected) selectedItem = std::move(descriptor);
            }
            break;
        case ReplayHudStage::Hotbar: {
            step = "hotbar";
            std::string hotbar{static_cast<char>(inventory.selected), static_cast<char>(kInventoryContainer), char(1)};
            if (!validSnapshotPacket(rt, hotbarId, hotbar)) return setFail("hotbar");
            out.push_back({hotbarId, std::move(hotbar)});
            break;
        }
        case ReplayHudStage::MainHand:
            step = "mainHand";
            out.push_back(mainHandPacket(rt, runtimeId, inventory.selected, selectedItem));
            break;
        case ReplayHudStage::Metadata:
            if (!appendMetadata()) return false;
            break;
        default: return setFail("unexpected HUD stage");
        }
    }
    return true;
    } catch (BadUpdate const&) {
        if (failStep && failStep->empty()) *failStep = step.empty() ? "BadUpdate" : step;
        return false;
    }
}
} // namespace playback::game::world::internal

namespace playback::platform::android::drivers {
void AndroidWorldActorDriver::setEntityPoseSampler(core::replay::EntityPoseSampler sampler) noexcept {
    auto& c = mContext;
    std::lock_guard lock(c.mutex);
    c.entityPoseSampler = sampler;
}

namespace {
struct ItemUsePayload {
    uintptr_t item;
    int32_t duration;
};

void* replayActor(Runtime& rt, WorldGuard g, int64_t id, uint64_t& rid, ProbeResult& key, bool& player) {
    auto const& a = rt.anchors();
    auto* level = liveLevel(g);
    if (!isSanePtr(level) || !isCodePtrInImage(a.levelFetchEntityVa, a)) return nullptr;
    using Fetch = void* (*)(void*, int64_t, bool);
    auto* actor = reinterpret_cast<Fetch>(mc::stripTag(a.levelFetchEntityVa))(level, id, false);
    if (!isSanePtr(actor)) return nullptr;
    auto const address = mc::stripTag(actor);
    uintptr_t vt{};
    auto reader = [](uintptr_t at, size_t size, void* out) { return readProcessMemory(mc::stripTag(at), size, out); };
    key = probeEntityComponentBytes(reader, address, kRuntimeIdComponentId, sizeof(rid), 0, &rid, sizeof(rid));
    if (key.stage != ProbeStage::ok || !rid || rid == UINT64_MAX || !reader(address, sizeof(vt), &vt)
        || !isValidVtable(vt, a) || mc::stripTag(vt) == mc::stripTag(a.vtableLocalPlayer)
        || probeEnttActorComponent<int64_t>(address, kActorUniqueIdComponentId) != id
        || probeEnttActorComponent<int32_t>(address, kDimensionTypeComponentId) != g.dimensionId) return nullptr;
    player = mc::stripTag(vt) == mc::stripTag(a.vtablePlayer) || mc::stripTag(vt) == mc::stripTag(a.vtableRemotePlayer);
    return actor;
}
} // namespace

Status AndroidWorldActorDriver::applyEntityMoveSample(WorldGuard g, core::format::EntityMoveSample const& move) {
    auto& c = mContext;
    return onGameThread(c, "applyEntityMoveSample", g, [&](Runtime& rt) -> Status {
        if (!core::protocol::isValidMoveSample(move)) return invalid("applyEntityMoveSample");
        syncAnimations(rt, g, {}, false);
        float prevX = move.x, prevZ = move.z;
        bool hasPrevPos = false;
        {
            auto const& a = rt.anchors();
            uint64_t preRid{};
            ProbeResult preKey{};
            bool prePlayer{};
            if (auto* preActor = replayActor(rt, g, move.actorUniqueId, preRid, preKey, prePlayer)) {
                void* statePtr{};
                StateVectorData stateData{};
                if (snapshotField(preActor, a.actorStateVectorOff, statePtr)
                    && snapshotField(statePtr, 0, stateData)
                    && std::isfinite(stateData.pos.x) && std::isfinite(stateData.pos.z)) {
                    prevX = stateData.pos.x;
                    prevZ = stateData.pos.z;
                    hasPrevPos = true;
                }
            }
        }
        if (!rt.applyEntityMoveSampleOnGameThread(move)) return failed("applyEntityMoveSample");
        uint64_t rid{};
        ProbeResult key{};
        bool player{};
        auto* actor = replayActor(rt, g, move.actorUniqueId, rid, key, player);
        auto const store = mUseStore.lock();
        auto const it = actor ? mTracks.try_emplace(move.actorUniqueId).first : mTracks.end();
        auto const action = core::replay::planReplayTrack(
            actor != nullptr, it != mTracks.end() && it->second.matches(rid, key), true
        );
        if (action == core::replay::ReplayTrackAction::Drop) {
            if (store) store->removeWalkAnimation(move.actorUniqueId);
            mTracks.erase(move.actorUniqueId);
            mItemUse.endUse(move.actorUniqueId);
            return okStatus();
        }
        auto& track = it->second;
        if (action == core::replay::ReplayTrackAction::Replace) {
            if (store) store->removeWalkAnimation(move.actorUniqueId);
            mItemUse.endUse(move.actorUniqueId);
            track = {rid, key.registry, key.entityId};
        }
        auto const movement = core::replay::beginReplayMove(track.state, move.isPlayer, player, move.onGround);
        if (movement.stepGlide) mc::syncReplayPoseFlags(actor, std::nullopt, true, false);
        if (!movement.firstMove) return okStatus();
        auto const& a = rt.anchors();
        bool const riding = mc::isActorRiding(actor, a);
        auto const update = core::replay::stepReplayMoveWalk(
            track.state, move.x - prevX, move.z - prevZ, hasPrevPos, riding, static_cast<int>(mUseTick)
        );
        if (update.publish) {
            auto const& walk = track.state.walk;
            mc::applyWalkAnimation(actor, a, walk.speedOld, walk.speedNew, walk.pos, update.distance);
            if (store) {
                store->queueWalkAnimation(
                    move.actorUniqueId, update.previousSpeed, walk.speedNew, update.previousPos, walk.pos
                );
            }
        }
        return okStatus();
    });
}
Status AndroidWorldActorDriver::resetEntityInterpolation(WorldGuard g, std::uint64_t id) {
    auto& c = mContext;
    return onGameThread(c, "resetEntityInterpolation", g, [&](Runtime& rt) {
        std::erase_if(mTracks, [&](auto const& entry) {
            if (entry.second.runtimeId != id) return false;
            if (auto store = mUseStore.lock()) store->removeWalkAnimation(entry.first);
            mItemUse.endUse(entry.first);
            return true;
        });
        return applied(rt.resetEntityInterpolationOnGameThread(id), "resetEntityInterpolation");
    });
}
void AndroidWorldActorDriver::syncUse(Runtime& rt, void* actor, int64_t id, bool hold) {
    auto const& a = rt.anchors();
    auto const address = mc::stripTag(actor);
    if (!hold && a.hasPlayerUseSyncAnchors()) {
        uintptr_t vptr{};
        bool const hasIsUsing = isCodePtrInImage(a.playerIsUsingItemVa, a)
            || (isCodePtrInImage(a.itemStackIsNullVa, a) && a.playerItemInUseOff >= 0);
        bool const hasSupplies = isCodePtrInImage(a.playerGetSuppliesVa, a) || a.playerSuppliesOff >= 0;
        bool const hasSelected = isCodePtrInImage(a.playerInvGetSelectedItemVa, a)
            || (a.suppliesContainerOff >= 0 && a.suppliesSelectedSlotOff >= 0 && a.containerGetItemSlotOff >= 0);
        bool const hasMaxDur = isCodePtrInImage(a.itemStackGetMaxUseDurationVa, a)
            || a.itemGetMaxUseDurationSlotOff >= 0;
        if (readProcessMemory(address, sizeof(vptr), &vptr) && isValidVtable(vptr, a)
            && mc::stripTag(vptr) == mc::stripTag(a.vtableRemotePlayer)
            && isCodePtrInImage(a.entityGetStatusFlagVa, a) && hasIsUsing && hasSupplies && hasSelected && hasMaxDur
            && isCodePtrInImage(a.playerStartUsingItemVa, a) && isCodePtrInImage(a.playerStopUsingItemVa, a)) {
            using GetFlag = bool (*)(void const*, int);
            using IsUsing = bool (*)(void const*);
            using ItemStackIsNull = bool (*)(void const*);
            using GetSupplies = void* (*)(void*);
            using GetSelected = void const* (*)(void const*);
            using ContainerGetItem = void const* (*)(void const*, int);
            using GetMaxDur = int (*)(void const*);
            using ItemGetMaxDur = int (*)(void const*, void const*);
            using StartUsing4 = void (*)(void*, void const*, int, uint8_t);
            using StartUsing3 = void (*)(void*, void const*, int);
            using StopUsing = void (*)(void*);
            auto const getFlag = reinterpret_cast<GetFlag>(mc::stripTag(a.entityGetStatusFlagVa));
            void* const ctxPtr = static_cast<std::byte*>(actor) + sizeof(void*);
            constexpr int kUsingItemFlag = 4;
            bool const usingFlag = getFlag(ctxPtr, kUsingItemFlag);
            bool isUsing = false;
            if (isCodePtrInImage(a.playerIsUsingItemVa, a)) {
                isUsing = reinterpret_cast<IsUsing>(mc::stripTag(a.playerIsUsingItemVa))(actor);
            } else {
                auto const isNull = reinterpret_cast<ItemStackIsNull>(mc::stripTag(a.itemStackIsNullVa));
                isUsing = !isNull(reinterpret_cast<void const*>(address + static_cast<size_t>(a.playerItemInUseOff)));
            }
            if (usingFlag && !isUsing) {
                void* supplies = nullptr;
                if (isCodePtrInImage(a.playerGetSuppliesVa, a)) {
                    supplies = reinterpret_cast<GetSupplies>(mc::stripTag(a.playerGetSuppliesVa))(actor);
                } else {
                    uintptr_t supAddr{};
                    if (readProcessMemory(address + static_cast<size_t>(a.playerSuppliesOff), sizeof(supAddr), &supAddr)) {
                        supplies = reinterpret_cast<void*>(mc::stripTag(supAddr));
                    }
                }
                if (isSanePtr(supplies)) {
                    void const* selected = nullptr;
                    if (isCodePtrInImage(a.playerInvGetSelectedItemVa, a)) {
                        selected = reinterpret_cast<GetSelected>(mc::stripTag(a.playerInvGetSelectedItemVa))(supplies);
                    } else {
                        auto const supBase = mc::stripTag(reinterpret_cast<uintptr_t>(supplies));
                        bool skip = false;
                        if (a.suppliesGateOff >= 0) {
                            uint8_t gate{};
                            if (!readProcessMemory(supBase + static_cast<size_t>(a.suppliesGateOff), sizeof(gate), &gate)) {
                                skip = true;
                            } else if (a.suppliesGateSkipIfNonZero ? (gate != 0) : (gate == 0)) {
                                skip = true;
                            }
                        }
                        if (!skip) {
                            uintptr_t containerAddr{};
                            int32_t slot = -1;
                            uintptr_t cVt{};
                            uintptr_t getItemFn{};
                            if (readProcessMemory(
                                    supBase + static_cast<size_t>(a.suppliesContainerOff),
                                    sizeof(containerAddr),
                                    &containerAddr
                                )
                                && isSaneAddr(containerAddr)
                                && readProcessMemory(
                                    supBase + static_cast<size_t>(a.suppliesSelectedSlotOff), sizeof(slot), &slot
                                )
                                && slot >= 0
                                && readProcessMemory(mc::stripTag(containerAddr), sizeof(cVt), &cVt)
                                && isValidVtable(cVt, a)
                                && readProcessMemory(
                                    mc::stripTag(cVt) + static_cast<size_t>(a.containerGetItemSlotOff),
                                    sizeof(getItemFn),
                                    &getItemFn
                                )
                                && isCodePtrInImage(getItemFn, a)) {
                                selected = reinterpret_cast<ContainerGetItem>(mc::stripTag(getItemFn))(
                                    reinterpret_cast<void const*>(mc::stripTag(containerAddr)), slot
                                );
                            }
                        }
                    }
                    if (isSanePtr(selected)) {
                        int maxDur = 0;
                        if (isCodePtrInImage(a.itemStackGetMaxUseDurationVa, a)) {
                            maxDur = reinterpret_cast<GetMaxDur>(mc::stripTag(a.itemStackGetMaxUseDurationVa))(selected);
                        } else {
                            auto const selBase = mc::stripTag(reinterpret_cast<uintptr_t>(selected));
                            uintptr_t ctrlAddr{};
                            uintptr_t itemAddr{};
                            uintptr_t itemVt{};
                            uintptr_t getDurFn{};
                            if (readProcessMemory(selBase + 8u, sizeof(ctrlAddr), &ctrlAddr)
                                && isSaneAddr(ctrlAddr)
                                && readProcessMemory(mc::stripTag(ctrlAddr), sizeof(itemAddr), &itemAddr)
                                && isSaneAddr(itemAddr)
                                && readProcessMemory(mc::stripTag(itemAddr), sizeof(itemVt), &itemVt)
                                && isValidVtable(itemVt, a)
                                && readProcessMemory(
                                    mc::stripTag(itemVt) + static_cast<size_t>(a.itemGetMaxUseDurationSlotOff),
                                    sizeof(getDurFn),
                                    &getDurFn
                                )
                                && isCodePtrInImage(getDurFn, a)) {
                                maxDur = reinterpret_cast<ItemGetMaxDur>(mc::stripTag(getDurFn))(
                                    reinterpret_cast<void const*>(mc::stripTag(itemAddr)), selected
                                );
                            }
                        }
                        if (maxDur > 0) {
                            if (a.playerStartUsingItemHasSource) {
                                reinterpret_cast<StartUsing4>(mc::stripTag(a.playerStartUsingItemVa))(
                                    actor, selected, maxDur, uint8_t{0}
                                );
                            } else {
                                reinterpret_cast<StartUsing3>(mc::stripTag(a.playerStartUsingItemVa))(
                                    actor, selected, maxDur
                                );
                            }
                        }
                    }
                }
            } else if (!usingFlag && isUsing) {
                reinterpret_cast<StopUsing>(mc::stripTag(a.playerStopUsingItemVa))(actor);
            }
        }
    }
    ItemUsePayload use{};
    void* component{};
    auto reader = [&](uintptr_t at, size_t size, void* out) {
        if (!readProcessMemory(mc::stripTag(at), size, out)) return false;
        if (out == &use) component = reinterpret_cast<void*>(at);
        return true;
    };
    auto probe = probeEntityComponentBytes(reader, address, a.itemInUseTypeHash, a.itemInUseStride, 0, &use, sizeof(use));
    if (probe.stage != ProbeStage::ok || !isSanePtr(component) || !isSaneAddr(use.item) || use.duration <= 0) {
        mItemUse.endUse(id);
        return;
    }
    auto* item = reinterpret_cast<void const*>(use.item);
    bool const movement = !hold && mc::itemUseTicksDuringMovement(address).value_or(false);
    auto const duration = hold ? mItemUse.holdBaseline(id, true, item, use.duration)
                               : mItemUse.step(id, true, item, use.duration, movement);
    if (duration != use.duration) writeField(component, a.itemInUseDurationOff, static_cast<int32_t>(duration));
}

bool AndroidWorldActorDriver::syncAnimations(Runtime& rt, WorldGuard g, std::optional<bool> bulk, bool hold) {
    std::shared_ptr<core::replay::EntityRenderPoseStore> store;
    std::optional<int64_t> subjectId;
    {
        std::lock_guard lock(mContext.mutex);
        // WorldDriver owns a mutable store; this driver publishes the walk intervals for its actors.
        store = std::const_pointer_cast<core::replay::EntityRenderPoseStore>(mContext.entityPoseSampler.store);
        subjectId = (mContext.presentationGuard == g) ? mContext.presentation.observer.subjectActorId : std::nullopt;
    }
    auto const tick = store ? store->lastCommittedTick() : -1;
    auto const previousStore = mUseStore.lock();
    auto const& a = rt.anchors();
    bool const ready = a.hasItemInUseComponentAnchors() && a.itemInUseTypeHash == fnv1a32("ItemInUseComponent")
        && a.itemInUseStride == sizeof(ItemUsePayload) && a.itemInUseItemOff == offsetof(ItemUsePayload, item)
        && a.itemInUseDurationOff == offsetof(ItemUsePayload, duration);

    struct Adapter {
        AndroidWorldActorDriver&                                      self;
        Runtime&                                                      rt;
        decltype(rt.anchors())                                        a;
        WorldGuard                                                    g;
        std::shared_ptr<core::replay::EntityRenderPoseStore> const&   previousStore;
        std::shared_ptr<core::replay::EntityRenderPoseStore> const&   store;
        int64_t                                                       tick;

        void onReset() {
            if (previousStore) {
                for (auto const& entry : self.mTracks) previousStore->removeWalkAnimation(entry.first);
            }
            self.mTracks.clear();
            self.mUseGuard = g;
            self.mUseStore = store;
            self.mUseTick = -1;
        }
        core::replay::ReplayTrackResolution<void*> resolveTrack(int64_t id, Track const& track) {
            uint64_t rid{};
            ProbeResult key{};
            bool player{};
            auto* actor = replayActor(rt, g, id, rid, key, player);
            return {actor, actor != nullptr && track.matches(rid, key), player, false};
        }
        void removeWalk(int64_t id, Track const&) {
            if (store) store->removeWalkAnimation(id);
        }
        void onBeginTickTrack(
            int64_t id, Track& track, void* actor, core::replay::ReplayTrackFinish const& finish, bool snap
        ) {
            if (finish.walk.publish) {
                auto const& walk = track.state.walk;
                mc::decayWalkDistPrev(actor, a);
                mc::applyWalkAnimation(actor, a, walk.speedOld, walk.speedNew, walk.pos, finish.walk.distance);
                if (store) {
                    store->queueWalkAnimation(
                        id, finish.walk.previousSpeed, walk.speedNew, finish.walk.previousPos, walk.pos
                    );
                }
            }
            mc::syncReplayPoseFlags(actor, track.state.grounded, finish.stepGlide, snap);
        }
        void onSyncItemUse(int64_t id, void* actor, bool holdUse) { self.syncUse(rt, actor, id, holdUse); }
        void onSyncSubjectFallback(int64_t id, bool holdUse) {
            uint64_t rid{};
            ProbeResult key{};
            bool player{};
            auto* actor = replayActor(rt, g, id, rid, key, player);
            if (actor && player) {
                self.syncUse(rt, actor, id, holdUse);
            } else {
                self.mItemUse.endUse(id);
            }
        }
        void onCommit(int, core::replay::ReplayAnimCommit const&) {
            // Idle decay runs after WorldDriver commits the movement samples for this tick.
            if (store) store->commitTick(tick);
            self.mUseTick = tick;
        }
    } adapter{*this, rt, a, g, previousStore, store, tick};

    // The pose store publishes the replay tick before this driver finishes its animation step.
    // Between ticks invalidate only the baseline; finish owns track removal.
    core::replay::ReplayAnimTickInput const input{
        .guardChanged       = mUseGuard != g,
        .storeChanged       = previousStore != store,
        .tick               = static_cast<int>(tick),
        .committedTick      = static_cast<int>(mUseTick),
        .bulkCatchUp        = bulk,
        .hold               = hold,
        .itemUseReady       = ready,
        .subjectId          = subjectId,
        .hasFollowerSubject = subjectId.has_value(),
        .followerIsPlayer   = false,
        .followerIsRecorder = false,
        .allowSubjectSync   = true,
        .dropOnHold         = false,
    };
    // coordinateReplayAnimTick invokes core::replay::finishReplayTrack for each active track.
    static_assert(requires(
        core::replay::ReplayTrackState&             trackState,
        core::replay::ReplayAnimSyncDecision const& decision,
        int                                         trackTick,
        bool                                        flag
    ) { core::replay::finishReplayTrack(trackState, decision, trackTick, flag, flag, flag, flag, flag); });
    return core::replay::coordinateReplayAnimTick(mTracks, mItemUse, input, adapter).ready;
}

Status AndroidWorldActorDriver::finishReplayActorTick(WorldGuard g, bool bulkCatchUp) {
    return onGameThread(mContext, "finishReplayActorTick", g, [&](Runtime& rt) -> Status {
        if (!syncAnimations(rt, g, bulkCatchUp, false)) return unavailable("finishReplayActorTick");
        return okStatus();
    });
}

Status AndroidWorldActorDriver::holdItemUseBetweenTicks(WorldGuard g) {
    return onGameThread(mContext, "holdItemUseBetweenTicks", g, [&](Runtime& rt) -> Status {
        if (!syncAnimations(rt, g, {}, true)) return unavailable("holdItemUseBetweenTicks");
        return okStatus();
    });
}

std::unique_ptr<game::IActorAccessCap> makeWorldActorDriver(game::Context& c) {
    return std::make_unique<AndroidWorldActorDriver>(c);
}
} // namespace playback::platform::android::drivers
