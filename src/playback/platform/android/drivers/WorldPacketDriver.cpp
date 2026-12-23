#include "playback/platform/android/drivers/WorldInternal.h"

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
        return applied(rt.injectPacketOnGameThread(id, data), "applyPacket");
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
