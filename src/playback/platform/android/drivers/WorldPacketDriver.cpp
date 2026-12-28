#include "playback/platform/android/drivers/WorldInternal.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include <cstddef>
#include <optional>
#include <string>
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

namespace playback::platform::android::detail {
std::optional<bool> divertRecordedHudPacket(game::Context& c, game::WorldGuard g, uint16_t id, std::string_view payload);
}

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
        bool injected = false;
        if (auto diverted = platform::android::detail::divertRecordedHudPacket(mContext, g, id, data)) {
            if (!*diverted) return applied(false, "applyPacket");
            injected = true;
        } else {
            injected = rt.injectPacketOnGameThread(id, data);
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

namespace {
struct AndroidFilteredNameTag {
    std::string                raw;
    std::optional<std::string> filtered{};
};
static_assert(sizeof(AndroidFilteredNameTag) == 56);
static_assert(offsetof(AndroidFilteredNameTag, filtered) == 24);

// Returns std::nullopt if unreadable (caller must not overwrite), or the live nametag (empty if absent/empty).
std::optional<std::string> readLivePlayerNametag(void* player) {
    struct SynchedData {
        uintptr_t begin, end, capacity;
        uint64_t  masks[6];
    } data{};
    static_assert(sizeof(SynchedData) == 72);
    auto reader = [](uintptr_t at, size_t n, void* dst) {
        at = mc::stripTag(at);
        return isSanePtr(reinterpret_cast<void const*>(at)) && readProcessMemory(at, n, dst);
    };
    auto const actor = mc::stripTag(reinterpret_cast<uintptr_t>(player));
    auto const probe = platform::android::probeEntityComponentBytes(
        reader, actor, fnv1a32("SynchedActorDataComponent"), sizeof(data), 0, &data, sizeof(data)
    );
    if (probe.stage != platform::android::ProbeStage::ok) return std::nullopt;
    auto const begin    = mc::stripTag(data.begin);
    auto const end      = mc::stripTag(data.end);
    auto const capacity = mc::stripTag(data.capacity);
    if ((data.begin || data.end || data.capacity)
        && (!isSanePtr(reinterpret_cast<void const*>(begin)) || !isSanePtr(reinterpret_cast<void const*>(end))
            || !isSanePtr(reinterpret_cast<void const*>(capacity)) || end < begin || capacity < end
            || (end - begin) % sizeof(uintptr_t) || (capacity - begin) % sizeof(uintptr_t)))
        return std::nullopt;
    auto const         count  = (end - begin) / sizeof(uintptr_t);
    constexpr uint16_t nameId = core::protocol::kActorDataKeyNametag;
    if (nameId >= count) return std::string{};
    uintptr_t ptr{};
    if (!reader(begin + nameId * sizeof(ptr), sizeof(ptr), &ptr)) return std::nullopt;
    if (!ptr) return std::string{};
    struct StringItem {
        uintptr_t      vtable;
        uint8_t        type;
        uint16_t       id;
        McLibcxxString value;
    } item{};
    static_assert(offsetof(StringItem, value) == 16);
    if (!reader(ptr, sizeof(item), &item) || item.id != nameId || item.type != 4) return std::nullopt;
    uint64_t words[3]{};
    static_assert(sizeof(words) == sizeof(McLibcxxString));
    std::memcpy(words, &item.value, sizeof(words));
    if ((words[0] & 1ULL) == 0ULL) {
        size_t const len = static_cast<size_t>((words[0] & 0xFFULL) >> 1u);
        if (len > 22u) return std::nullopt;
        return std::string(reinterpret_cast<char const*>(words) + 1u, len);
    }
    size_t const len     = static_cast<size_t>(words[1]);
    size_t const cap     = static_cast<size_t>(words[0] & ~uint64_t{1});
    uintptr_t    rawAddr = mc::stripTag(static_cast<uintptr_t>(words[2]));
    if (len == 0) return std::string{};
    if (len > 4096u || len >= cap || !isSaneAddr(rawAddr)) return std::nullopt;
    std::string out(len, '\0');
    if (!reader(rawAddr, len, out.data())) return std::nullopt;
    return out;
}
} // namespace

void restoreReplayNametag(Runtime& rt, void* player, core::protocol::AddPlayerHeader const& spawn) {
    if (!isSanePtr(player) || !rt.isOnGameThread()) return;
    auto const& a = rt.anchors();
    auto const  uid =
        probeEnttActorComponent<int64_t>(mc::stripTag(reinterpret_cast<uintptr_t>(player)), kActorUniqueIdComponentId);
    auto const liveName = readLivePlayerNametag(player);

    std::optional<std::string> desiredName;
    if (uid && liveName) {
        using Action = core::replay::ReplayNametagRepairAction;
        switch (core::replay::planReplayNametagRepair(*liveName, spawn.name, *uid)) {
        case Action::ApplyResolvedName:
            desiredName = core::protocol::resolveSpawnPlayerName(spawn.name, *uid);
            break;
        case Action::ReplaceFallbackWithValidName:
            desiredName = std::string(spawn.name);
            break;
        case Action::KeepLive:
            break;
        }
    }

    if (desiredName && isCodePtrInImage(a.actorSetNameTagVa, a)) {
        AndroidFilteredNameTag tag{.raw = std::move(*desiredName), .filtered = std::nullopt};
        reinterpret_cast<void (*)(void*, AndroidFilteredNameTag const*)>(mc::stripTag(a.actorSetNameTagVa))(
            player, &tag
        );
    }

    if (isCodePtrInImage(a.entitySetStatusFlagVa, a)) {
        auto const setStatusFlag =
            reinterpret_cast<void (*)(void*, int, bool)>(mc::stripTag(a.entitySetStatusFlagVa));
        auto* const entity = static_cast<std::byte*>(player) + sizeof(void*);
        setStatusFlag(entity, static_cast<int>(core::protocol::kActorFlagCanShowNametag), true);
        setStatusFlag(entity, static_cast<int>(core::protocol::kActorFlagAlwaysShowNametag), true);
    }
}

} // namespace playback::game::world
