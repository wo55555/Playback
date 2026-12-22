#pragma once
#include "playback/game/System.h"
#include "playback/game/caps/WorldTypes.h"
#include "playback/core/replay/EntityRenderPoseStore.h"

#include <span>

namespace playback::game::world {
// The sampler borrows the driver's store. Synchronize the entire call with replacement and removal.
void setEntityPoseSampler(Context&, core::replay::EntityPoseSampler) noexcept;

struct ActorCaptureOptions {
    std::span<ActorKey const> knownActors{};
    ActorKey                  excludeActor{};      // when non-zero (uniqueId != 0 || runtimeId != 0), omit matching actor from `actors`
    bool                      includeLocalActor{false};
    ActorDetail               localDetail{ActorDetail::Pose};
    ActorDetail               unknownDetail{ActorDetail::WithSpawn};
};

struct ActorCaptureBatch {
    std::vector<ActorState>   actors;
    std::optional<ActorState> localActor;
};

[[nodiscard]] Result<ActorCaptureBatch> captureActorStates(
    Context&,
    WorldGuard,
    ActorCaptureOptions const&
);
[[nodiscard]] Result<std::optional<ActorState>> readLocalActor(Context&, WorldGuard, ActorDetail);
[[nodiscard]] Result<std::vector<ActorKey>> enumerateActors(Context&, WorldGuard);
[[nodiscard]] Result<std::optional<ActorState>> readActorState(Context&, WorldGuard, ActorKey, ActorDetail);
[[nodiscard]] Result<std::vector<Packet>> readInventoryAndHud(Context&, WorldGuard, ActorKey);
[[nodiscard]] Result<std::string> serializeItemRegistry(Context&, WorldGuard);

[[nodiscard]] Status applyEntityMoveSample(Context&, WorldGuard, core::format::EntityMoveSample const&);
[[nodiscard]] Status resetEntityInterpolation(Context&, WorldGuard, std::uint64_t runtimeId);
[[nodiscard]] Status holdItemUseBetweenTicks(Context&, WorldGuard);
}
