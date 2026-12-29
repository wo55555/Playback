#pragma once
#include "playback/game/System.h"
#include "playback/game/caps/WorldTypes.h"
#include "playback/core/replay/EntityRenderPoseStore.h"

#include <span>
#include <utility>

namespace playback::game {
namespace world {
struct ActorCaptureOptions {
    std::span<ActorKey const> knownActors{};
    ActorKey                  excludeActor{};      // when non-zero (uniqueId != 0 || runtimeId != 0), omit matching actor from `actors`
    bool                      includeLocalActor{false};
    ActorDetail               localDetail{ActorDetail::Pose};
    ActorDetail               unknownDetail{ActorDetail::WithSpawn};
    // Omitted for snapshots and non-recording callers. -1 requests the first valid selection.
    std::optional<int> previousLocalSlot{};
};

struct ActorCaptureBatch {
    std::vector<ActorState>   actors;
    std::optional<ActorState> localActor;
    // Native PlayerEquipment (inventory hand only), including an explicit air stack on empty slots.
    std::optional<Packet> localMainHand;
};

}

class IActorAccessCap {
public:
    virtual ~IActorAccessCap() = default;
    // The sampler borrows the driver's store. Synchronize the entire call with replacement and removal.
    virtual void setEntityPoseSampler(core::replay::EntityPoseSampler) noexcept = 0;
    [[nodiscard]] virtual Result<world::ActorCaptureBatch> captureActorStates(WorldGuard, world::ActorCaptureOptions const&) = 0;
    [[nodiscard]] virtual Result<std::optional<ActorState>> readLocalActor(WorldGuard, ActorDetail) = 0;
    [[nodiscard]] virtual Result<std::vector<ActorKey>> enumerateActors(WorldGuard) = 0;
    [[nodiscard]] virtual Result<std::optional<ActorState>> readActorState(WorldGuard, ActorKey, ActorDetail) = 0;
    [[nodiscard]] virtual Result<std::vector<Packet>> readInventoryAndHud(WorldGuard, ActorKey) = 0;
    [[nodiscard]] virtual Result<std::vector<Packet>> readLocalInventoryAndHud(WorldGuard guard, ActorKey key) {
        return readInventoryAndHud(guard, key);
    }
    [[nodiscard]] virtual Result<std::string> serializeItemRegistry(WorldGuard) = 0;
    [[nodiscard]] virtual Status applyEntityMoveSample(WorldGuard, core::format::EntityMoveSample const&) = 0;
    [[nodiscard]] virtual Status resetEntityInterpolation(WorldGuard, std::uint64_t runtimeId) = 0;
    [[nodiscard]] virtual Status finishReplayActorTick(WorldGuard, bool bulkCatchUp) = 0;
    [[nodiscard]] virtual Status holdItemUseBetweenTicks(WorldGuard) = 0;
};

[[nodiscard]] IActorAccessCap& actorAccessCap(Context&) noexcept;

namespace world {
inline void setEntityPoseSampler(Context& ctx, core::replay::EntityPoseSampler sampler) noexcept {
    actorAccessCap(ctx).setEntityPoseSampler(std::move(sampler));
}
[[nodiscard]] inline Result<ActorCaptureBatch> captureActorStates(
    Context& ctx, WorldGuard guard, ActorCaptureOptions const& options
) {
    return actorAccessCap(ctx).captureActorStates(guard, options);
}
[[nodiscard]] inline Result<std::optional<ActorState>> readLocalActor(Context& ctx, WorldGuard guard, ActorDetail detail) {
    return actorAccessCap(ctx).readLocalActor(guard, detail);
}
[[nodiscard]] inline Result<std::vector<ActorKey>> enumerateActors(Context& ctx, WorldGuard guard) {
    return actorAccessCap(ctx).enumerateActors(guard);
}
[[nodiscard]] inline Result<std::optional<ActorState>> readActorState(
    Context& ctx, WorldGuard guard, ActorKey key, ActorDetail detail
) {
    return actorAccessCap(ctx).readActorState(guard, key, detail);
}
[[nodiscard]] inline Result<std::vector<Packet>> readInventoryAndHud(Context& ctx, WorldGuard guard, ActorKey key) {
    return actorAccessCap(ctx).readInventoryAndHud(guard, key);
}
[[nodiscard]] inline Result<std::vector<Packet>> readLocalInventoryAndHud(Context& ctx, WorldGuard guard, ActorKey key) {
    return actorAccessCap(ctx).readLocalInventoryAndHud(guard, key);
}
[[nodiscard]] inline Result<std::string> serializeItemRegistry(Context& ctx, WorldGuard guard) {
    return actorAccessCap(ctx).serializeItemRegistry(guard);
}
[[nodiscard]] inline Status applyEntityMoveSample(Context& ctx, WorldGuard guard, core::format::EntityMoveSample const& sample) {
    return actorAccessCap(ctx).applyEntityMoveSample(guard, sample);
}
[[nodiscard]] inline Status resetEntityInterpolation(Context& ctx, WorldGuard guard, std::uint64_t runtimeId) {
    return actorAccessCap(ctx).resetEntityInterpolation(guard, runtimeId);
}
[[nodiscard]] inline Status finishReplayActorTick(Context& ctx, WorldGuard guard, bool bulkCatchUp) {
    return actorAccessCap(ctx).finishReplayActorTick(guard, bulkCatchUp);
}
[[nodiscard]] inline Status holdItemUseBetweenTicks(Context& ctx, WorldGuard guard) {
    return actorAccessCap(ctx).holdItemUseBetweenTicks(guard);
}
}
}
