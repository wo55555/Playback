#include "playback/platform/android/drivers/WorldInternal.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include <type_traits>

namespace playback::game {
// The capture callback runs before forward(); replay must also look up the actor before injecting the removal.
core::protocol::ActorSpawnIds resolveEquipmentRemoval(Context& c, WorldGuard guard, std::string_view payload) {
    using namespace platform::android::detail;
    if (payload.size() > 10 || !guard.sessionId || !runtime().isOnGameThread() || currentGuard(c) != guard) return {};
    auto uid = core::protocol::parseRemoveActorUniqueId(payload);
    if (!uid || !*uid || *uid == -1 || core::protocol::encodeRemoveActor(*uid) != payload) return {};
    auto const& a     = runtime().anchors();
    auto        level = world::internal::liveLevel(guard);
    if (!isSanePtr(level) || !isCodePtrInImage(a.levelFetchEntityVa, a)) return {};
    using Fetch = void* (*)(void*, int64_t, bool);
    auto raw    = reinterpret_cast<Fetch>(mc::stripTag(a.levelFetchEntityVa))(level, *uid, false);
    if (!isSanePtr(raw)) return {};
    auto const actor = mc::stripTag(raw);
    if (probeEnttActorComponent<int64_t>(actor, kActorUniqueIdComponentId) != uid) return {};
    return {*uid, probeEnttActorComponent<uint64_t>(actor, platform::android::kRuntimeIdComponentId).value_or(0)};
}
} // namespace playback::game

namespace playback::platform::android::drivers {
using namespace game;
using namespace game::world::internal;

namespace {
// Non-trivial return selects the AAPCS64 indirect result register (x8) for unique_ptr<Packet>.
struct RawUniquePtr {
    void* ptr = nullptr;
    RawUniquePtr() noexcept = default;
    ~RawUniquePtr() noexcept {}
};
static_assert(!std::is_trivially_destructible_v<RawUniquePtr>);
using GetFullPacketFn = RawUniquePtr (*)(void const*);

uintptr_t checkedVirtual(void const* object, int slot, AndroidGameAnchors const& a, uintptr_t expectedTable = 0) {
    uintptr_t table{}, fn{};
    if (slot < 0 || !isSanePtr(object) || !readProcessMemory(mc::stripTag(object), sizeof(table), &table)
        || !isSaneAddr(table) || (expectedTable && mc::stripTag(table) != mc::stripTag(expectedTable)))
        return 0;
    if (!readProcessMemory(mc::stripTag(table) + sizeof(uintptr_t) * slot, sizeof(fn), &fn) || !isCodePtrInImage(fn, a))
        return 0;
    return mc::stripTag(fn);
}

bool hasMapPixels(void const* saved, int32_t colorsOff) {
    constexpr size_t bytes = 128u * 128u * 4u;
    uintptr_t bounds[2]{};
    if (!readProcessMemory(mc::stripTag(saved) + colorsOff, sizeof(bounds), bounds)) return false;
    auto const begin = mc::stripTag(bounds[0]);
    auto const end   = mc::stripTag(bounds[1]);
    if (!isSaneAddr(begin) || end <= begin || end - begin != bytes) return false;
    auto pixels = std::make_unique_for_overwrite<uint8_t[]>(bytes);
    return readProcessMemory(begin, bytes, pixels.get())
        && std::any_of(pixels.get(), pixels.get() + bytes, [](uint8_t b) { return b != 0; });
}

void* checkedLevel(AndroidGameAnchors const& a, Context& c, WorldGuard g, void* ci) {
    if (!isSanePtr(ci) || c.levelSession.load() != g.sessionId) return nullptr;
    if (!isCodePtrInImage(a.ciGetLevelVa, a) || a.ciGetLevelSlot < 0) return nullptr;
    auto getLevel = mc::stripTag(a.ciGetLevelVa);
    if (isSaneAddr(a.vtableClientInstance)) {
        if (auto fn = checkedVirtual(ci, a.ciGetLevelSlot, a, a.vtableClientInstance)) getLevel = fn;
    }
    auto* level = reinterpret_cast<CiPtrFn>(getLevel)(ci);
    return isSanePtr(level) && level == c.level.load() ? level : nullptr;
}

uint64_t localPlayerRuntimeId(Runtime& rt, Context& c, WorldGuard g) {
    auto const& a = rt.anchors();
    if (!a.textStart || a.textEnd <= a.textStart || currentGuard(c) != g) return 0;
    if (!isCodePtrInImage(a.ciGetLocalPlayerVa, a)) return 0;
    auto* ci = c.clientInstance.load();
    if (!checkedLevel(a, c, g, ci)) return 0;
    auto getLocal = mc::stripTag(a.ciGetLocalPlayerVa);
    if (isSaneAddr(a.vtableClientInstance) && a.ciGetLocalPlayerSlot >= 0) {
        if (auto fn = checkedVirtual(ci, a.ciGetLocalPlayerSlot, a, a.vtableClientInstance)) getLocal = fn;
    }
    auto* player = reinterpret_cast<CiGetLocalPlayerFn>(getLocal)(ci);
    if (!isSanePtr(player)) return 0;
    auto const id =
        probeEnttActorComponent<uint64_t>(mc::stripTag(player), platform::android::kRuntimeIdComponentId).value_or(0);
    return id && id != UINT64_MAX ? id : 0;
}

void backfillHeldMaps(Runtime& rt, Context& c, WorldGuard g, uint64_t runtimeId, bool reset = false) {
    static thread_local bool backfilling = false;
    if (backfilling || !rt.isPacketReplayReady() || currentGuard(c) != g) return;
    struct ScopedFlag {
        ScopedFlag() { backfilling = true; }
        ~ScopedFlag() { backfilling = false; }
    } guard;

    auto const& a = rt.anchors();
    if (!a.textStart || a.textEnd <= a.textStart) return;
    if (a.levelGetMapSavedDataSlot < 0 || !isCodePtrInImage(a.mapItemSavedDataGetFullDataPacketVa, a)
        || a.mapItemSavedDataColorsOff < 0)
        return;
    auto* level = checkedLevel(a, c, g, c.clientInstance.load());
    if (!level) return;

    core::replay::HeldMapBackfillTracker::Hands reqs{};
    {
        std::lock_guard lock(c.mutex);
        auto&           state = c.observed;
        if (state.session != g.sessionId) return;
        auto hand = [&](uint16_t key) -> std::optional<int64_t> {
            auto it = state.equipment.find({key, runtimeId});
            if (it == state.equipment.end()) return {};
            return core::protocol::readEquipmentMapId(it->second.payload);
        };
        auto const mainHand = hand(ids::PlayerEquipment);
        auto const offHand  = hand(uint16_t(ids::PlayerEquipment | 0x8000u));
        reqs = core::replay::updateReplayHeldMaps(state.heldMaps, runtimeId, mainHand, offHand, reset);
        if (!reqs[0] && !reqs[1]) return;
    }

    using GetSavedDataFn = void* (*)(void*, int64_t);
    auto getFullPacket = reinterpret_cast<GetFullPacketFn>(mc::stripTag(a.mapItemSavedDataGetFullDataPacketVa));
    for (auto const& mapId : reqs) {
        if (!mapId) continue;
        if (currentGuard(c) != g) return;
        auto getSaved = reinterpret_cast<GetSavedDataFn>(checkedVirtual(level, a.levelGetMapSavedDataSlot, a));
        if (!getSaved) return;
        auto* saved = getSaved(level, *mapId);
        if (!isSanePtr(saved) || !hasMapPixels(saved, a.mapItemSavedDataColorsOff)) continue;
        auto raw = getFullPacket(saved);
        if (!isSanePtr(raw.ptr)) continue;
        // Itanium virtual destructor pair at the Packet vtable address point: D1 followed by D0.
        enum PacketDestructor { Complete, Deleting };
        using DeletePacket = void (*)(void*);
        auto destroy = reinterpret_cast<DeletePacket>(checkedVirtual(raw.ptr, Deleting, a));
        if (!destroy) continue;
        std::unique_ptr<void, DeletePacket> packet(raw.ptr, destroy);
        auto wire = rt.writeNativePacket(packet.get());
        packet.reset();
        if (!wire.empty() && currentGuard(c) == g) rt.injectPacketOnGameThread(ids::MapData, wire);
    }
}
} // namespace

class AndroidWorldPacketDriver final : public game::IWorldPacketCap {
    game::Context& mContext;

public:
    explicit AndroidWorldPacketDriver(game::Context& c) : mContext(c) {}

    void setReplayDefaultGameType(std::int32_t gameType) noexcept override;
    Status applyPacket(WorldGuard, std::uint16_t id, std::string_view payload) override;
};

void AndroidWorldPacketDriver::setReplayDefaultGameType(std::int32_t gameType) noexcept {
    platform::android::detail::setReplayDefaultGameType(core::protocol::resolvePlayerGameType(gameType, 0));
}

Status AndroidWorldPacketDriver::applyPacket(WorldGuard g, std::uint16_t id, std::string_view data) {
    return onGameThread(mContext, "applyPacket", g, [&](Runtime& rt) -> Status {
        using Route = core::replay::ReplayPacketRoute;
        auto const route = core::replay::classifyReplayPacketRoute(id);
        if (route == Route::RejectInvalid) return invalid("applyPacket");
        if (!rt.isPacketReplayReady()) return unavailable("applyPacket");
        core::protocol::ActorSpawnIds removed{};
        if (id == ids::RemoveActor) removed = game::resolveEquipmentRemoval(mContext, g, data);
        bool const injected = rt.injectPacketOnGameThread(id, data);
        if (injected && id == ids::PlayerEquipment && currentGuard(mContext) == g && rt.isPacketCodecReady()) {
            auto const& p = rt.anchors().packets;
            if (p.mobEquipmentRuntimeIdOff >= 0 && p.mobEquipmentSelectedSlotOff >= 0
                && p.mobEquipmentContainerIdOff >= 0) {
                ScopedMcSharedPtr pktGuard(rt.createNativePacket(ids::PlayerEquipment));
                if (isSanePtr(pktGuard.sp.ptr) && rt.readNativePacket(pktGuard.sp.ptr, data)) {
                    auto const* base         = static_cast<std::uint8_t const*>(pktGuard.sp.ptr);
                    auto const  runtimeId    = readField<std::uint64_t>(base, p.mobEquipmentRuntimeIdOff);
                    auto const  selectedSlot = readField<std::int32_t>(base, p.mobEquipmentSelectedSlotOff);
                    auto const  containerId  = readField<std::uint8_t>(base, p.mobEquipmentContainerIdOff);
                    if (core::replay::shouldObserveReplayHotbarSlot(id, containerId, selectedSlot)) {
                        core::replay::PacketStreamer::observeEntityHotbarSlot(
                            runtimeId,
                            static_cast<std::uint8_t>(selectedSlot)
                        );
                    }
                }
            }
        }
        auto const preview = core::replay::planReplayHeldMap(id, injected, true, true);
        if (preview.observe || preview.target != core::replay::ReplayHeldMapTarget::None) {
            bool const current = currentGuard(mContext) == g;
            if (!current) return applied(injected, "applyPacket");
            std::optional<uint64_t> addPlayerRuntimeId;
            if (route == Route::AddPlayer) {
                if (auto player = core::protocol::parseAddPlayerHeader(data);
                    player && player->runtimeId && player->runtimeId != UINT64_MAX)
                    addPlayerRuntimeId = player->runtimeId;
            }
            core::replay::ReplayHeldMapPlan heldMapPlan{};
            {
                std::lock_guard lock(mContext.mutex);
                auto&           state = mContext.observed;
                heldMapPlan = core::replay::planReplayHeldMap(id, injected, current, state.session == g.sessionId);
                if (heldMapPlan.clearSession) {
                    state.heldMaps.clear();
                    return applied(injected, "applyPacket");
                }
                if (heldMapPlan.observe) core::protocol::observeActorEquipment(state.equipment, id, data, removed);
                if (heldMapPlan.evict) {
                    if (id == ids::RemoveActor) state.heldMaps.erase(removed.runtimeId);
                    else if (addPlayerRuntimeId) state.heldMaps.erase(*addPlayerRuntimeId);
                }
            }
            switch (heldMapPlan.target) {
            case core::replay::ReplayHeldMapTarget::EquipmentActor: {
                auto bytes = data;
                if (auto runtimeId = core::protocol::readVarUInt(bytes)) backfillHeldMaps(rt, mContext, g, *runtimeId);
                break;
            }
            case core::replay::ReplayHeldMapTarget::AddedPlayer:
                if (addPlayerRuntimeId) backfillHeldMaps(rt, mContext, g, *addPlayerRuntimeId, heldMapPlan.reset);
                break;
            case core::replay::ReplayHeldMapTarget::Local:
                if (auto localId = localPlayerRuntimeId(rt, mContext, g)) backfillHeldMaps(rt, mContext, g, localId);
                break;
            case core::replay::ReplayHeldMapTarget::None:
                break;
            }
        }
        return applied(injected, "applyPacket");
    });
}

std::unique_ptr<game::IWorldPacketCap> makeWorldPacketDriver(game::Context& c) {
    return std::make_unique<AndroidWorldPacketDriver>(c);
}
} // namespace playback::platform::android::drivers

namespace playback::game::world {
using namespace internal;

void restoreReplayNametag(Runtime& rt, void* player, core::protocol::AddPlayerHeader const& spawn) try {
    // Our synthetic SetActorData also runs the post-dispatch repair hook.
    static thread_local bool repairing = false;
    if (repairing) return;
    struct ScopedFlag {
        bool& flag;
        explicit ScopedFlag(bool& f) noexcept : flag(f) { flag = true; }
        ~ScopedFlag() { flag = false; }
    } guard(repairing);

    // Old recordings and minimal spawns may carry only the AddPlayer header name.
    auto metadata = playerMetadata(player, spawn.name, false, true);
    if (metadata.empty()) return;
    if (duplicateDataItemType(rt)) metadata = playerMetadata(player, spawn.name, true, true);
    auto wire = actorDataPayload(spawn.runtimeId, metadata);
    if (!validSnapshotPacket(rt, ids::SetActorData, wire) || !rt.injectPacketOnGameThread(ids::SetActorData, wire))
        log::warn(activeContext(), "Failed to restore replay player nametag for runtime {}", spawn.runtimeId);
} catch (BadUpdate const&) {
    log::warn(activeContext(), "Unable to read replay player metadata for runtime {}", spawn.runtimeId);
}

} // namespace playback::game::world
