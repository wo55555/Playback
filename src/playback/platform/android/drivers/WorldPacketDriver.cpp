#include "playback/platform/android/drivers/WorldInternal.h"
#include "playback/core/replay/PacketStreamer.h"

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
        if (!id || id == ids::FullChunkData || id == ids::SubChunkPacket) return invalid("applyPacket");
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
                    if (containerId == 0 && selectedSlot >= 0 && selectedSlot <= 8) {
                        core::replay::PacketStreamer::observeEntityHotbarSlot(
                            runtimeId,
                            static_cast<std::uint8_t>(selectedSlot)
                        );
                    }
                }
            }
        }
        if (injected && core::protocol::isActorEquipmentEvent(id) && currentGuard(mContext) == g) {
            std::lock_guard lock(mContext.mutex);
            auto&           state = mContext.observed;
            if (state.session == g.sessionId) core::protocol::observeActorEquipment(state.equipment, id, data, removed);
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
