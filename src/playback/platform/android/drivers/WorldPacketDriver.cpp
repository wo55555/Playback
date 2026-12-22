#include "playback/platform/android/drivers/WorldInternal.h"

namespace playback::game::world {
using namespace internal;

void setReplayDefaultGameType(Context&, int32_t gameType) noexcept {
    platform::android::detail::setReplayDefaultGameType(core::protocol::resolvePlayerGameType(gameType, 0));
}

Status applyPacket(Context& c, WorldGuard g, uint16_t id, std::string_view data) {
    return onGameThread(c, "applyPacket", g, [&](Runtime& rt) -> Status {
        if (!id || id == ids::FullChunkData || id == ids::SubChunkPacket) return invalid("applyPacket");
        if (!rt.isPacketReplayReady()) return unavailable("applyPacket");
        return applied(rt.injectPacketOnGameThread(id, data), "applyPacket");
    });
}

void restoreReplayNametag(Runtime& rt, void* player, core::protocol::AddPlayerHeader const& spawn) try {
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
