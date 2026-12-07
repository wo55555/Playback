#include "ReplayEntityVisibility.h"

#include "ReplayFirstPersonHandHooks.h"
#include "ReplayHudVisibility.h"
#include "playback/Playback.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/gui/Font.h"
#include "mc/client/particle/ParticleEngine.h"
#include "mc/client/particlesystem/particle/ParticleSystemEngine.h"
#include "mc/client/renderer/BaseActorRenderContext.h"
#include "mc/client/renderer/Tessellator.h"
#include "mc/client/renderer/actor/ActorRenderDispatcher.h"
#include "mc/deps/core/math/Color.h"
#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/deps/minecraft_renderer/objects/NameTagRenderObject.h"
#include "mc/entity/components/ActorUniqueIDComponent.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorCategory.h"
#include "mc/world/actor/ActorType.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace playback::visuals {

namespace {

struct VisibilityState {
    EntityVisibilitySnapshot snapshot;
    bool                     filtersActors{};
};

std::atomic<std::shared_ptr<VisibilityState const>> gState;
// Mirrors gState so the per-actor check can skip the shared_ptr load when nothing is hidden.
std::atomic_bool gFiltersActors{false};
std::atomic_bool gHideParticles{false};

[[nodiscard]] bool filtersAnyActor(EntityVisibilitySnapshot const& s) {
    return !s.hiddenUniqueIds.empty() || s.hidePlayers || s.hideSpectators || s.hideHostileMobs || s.hidePassiveMobs
        || s.hideItemDrops || s.hideXpOrbs || s.hideProjectiles || s.hideOtherEntities;
}

[[nodiscard]] bool hasTypeFlag(uint32_t type, ActorType flag) {
    auto const bits = static_cast<uint32_t>(flag);
    return (type & bits) == bits;
}

[[nodiscard]] bool isProjectileType(uint32_t type) {
    return hasTypeFlag(type, ActorType::Projectile) || type == static_cast<uint32_t>(ActorType::FireworksRocket)
        || type == static_cast<uint32_t>(ActorType::FishingHook)
        || type == static_cast<uint32_t>(ActorType::EyeOfEnder);
}

[[nodiscard]] bool isCategoryHidden(EntityVisibilitySnapshot const& s, Actor const& actor) {
    if (actor.isPlayer()) return s.hidePlayers || (s.hideSpectators && actor.isSpectator());
    switch (replayEntityFilterCategory(actor)) {
    case EntityFilterCategory::ItemDrops:
        return s.hideItemDrops;
    case EntityFilterCategory::XpOrbs:
        return s.hideXpOrbs;
    case EntityFilterCategory::Projectiles:
        return s.hideProjectiles;
    case EntityFilterCategory::HostileMobs:
        return s.hideHostileMobs;
    case EntityFilterCategory::PassiveMobs:
        return s.hidePassiveMobs;
    default:
        return s.hideOtherEntities;
    }
}

[[nodiscard]] bool isFilteredOut(Actor const& actor) {
    // The first-person hand pass draws the camera's own arm, not a replayed body.
    return isReplayEntityFilteredOut(actor) && !isReplayFirstPersonHandPass();
}

using RenderBasic  = void (ActorRenderDispatcher::*)(BaseActorRenderContext&, Actor&, bool);
using RenderPosRot = void (ActorRenderDispatcher::*)(BaseActorRenderContext&, Actor&, Vec3 const&, Vec2 const&, bool);
using RenderCamera =
    void (ActorRenderDispatcher::*)(BaseActorRenderContext&, Actor&, Vec3 const&, Vec3 const&, Vec2 const&, bool);

LL_TYPE_INSTANCE_HOOK(
    EntityVisibilityRenderBasicHook,
    ll::memory::HookPriority::Lowest,
    ActorRenderDispatcher,
    static_cast<RenderBasic>(&ActorRenderDispatcher::render),
    void,
    BaseActorRenderContext& context,
    Actor&                  entity,
    bool                    ignoreLighting
) {
    if (isFilteredOut(entity)) return;
    origin(context, entity, ignoreLighting);
}

LL_TYPE_INSTANCE_HOOK(
    EntityVisibilityRenderPosRotHook,
    ll::memory::HookPriority::Lowest,
    ActorRenderDispatcher,
    static_cast<RenderPosRot>(&ActorRenderDispatcher::render),
    void,
    BaseActorRenderContext& context,
    Actor&                  entity,
    Vec3 const&             pos,
    Vec2 const&             rot,
    bool                    ignoreLighting
) {
    if (isFilteredOut(entity)) return;
    origin(context, entity, pos, rot, ignoreLighting);
}

LL_TYPE_INSTANCE_HOOK(
    EntityVisibilityRenderCameraHook,
    ll::memory::HookPriority::Lowest,
    ActorRenderDispatcher,
    static_cast<RenderCamera>(&ActorRenderDispatcher::render),
    void,
    BaseActorRenderContext& context,
    Actor&                  entity,
    Vec3 const&             cameraTargetPos,
    Vec3 const&             pos,
    Vec2 const&             rot,
    bool                    ignoreLighting
) {
    if (isFilteredOut(entity)) return;
    origin(context, entity, cameraTargetPos, pos, rot, ignoreLighting);
}

using ll::memory_literals::operator""_sig;

struct ActorBatchHookTag {};

// Most bodies are drawn by a batched pass that never calls ActorRenderDispatcher::render. Refusing a
// hidden actor here sends it down the per-actor fallback, where the render hooks above skip it.
LL_TYPE_STATIC_HOOK(
    EntityVisibilityBatchAddHook,
    ll::memory::HookPriority::Normal,
    ActorBatchHookTag,
    "41 56 56 57 53 48 83 EC 38 48 8B 05 ?? ?? ?? ?? 48 31 E0 48 89 44 24 30 48 8B 01 48 85 C0 0F 84 ?? ?? ?? ?? 49 8B 18 48 85 DB 0F 84"_sig,
    bool,
    void*  batch,
    Actor& actor,
    void*  key,
    bool   flag
) {
    if (isFilteredOut(actor)) return false;
    return origin(batch, actor, key, flag);
}

struct ActorShadowEntry {
    uint8_t flag;
    Vec3    pos;
    float   radius;
};
static_assert(sizeof(ActorShadowEntry) == 20);

struct ActorShadowCollection {
    void*             header[2];
    ActorShadowEntry* begin;
    ActorShadowEntry* end;
    ActorShadowEntry* capacity;
};

// Offset of the renderer's std::vector<Actor*> that the shadow pass walks.
constexpr std::ptrdiff_t ShadowActorListOffset = 640;

using ShadowPositionFn = Vec3* (*)(Vec3*, EntityContext const*);

[[nodiscard]] ShadowPositionFn shadowPositionFn() {
    static ShadowPositionFn const fn = reinterpret_cast<ShadowPositionFn>(
        "56 57 53 48 83 EC 30 0F 29 74 24 20 4C 8B 42 08 8B 42 10 45 8B 48 50 4D 8B 50 48"_sig.resolve(true)
    );
    return fn;
}

// Blob shadows are collected for every rendered actor in one pass, separate from the body render
// hooks above. Each entry only carries the position the pass computed for its actor, so hidden
// actors' entries are dropped by recomputing that same position.
LL_TYPE_STATIC_HOOK(
    EntityShadowExtractHook,
    ll::memory::HookPriority::Normal,
    ActorBatchHookTag,
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 38 01 00 00 48 8D AC 24 80 00 00 00 44 0F 29 8D A0 00 00 00 44 0F 29 85 90 00 00 00 0F 29 BD 80 00 00 00 0F 29 75 70 48 C7 45 68 FE FF FF FF 48 89 CF"_sig,
    ActorShadowCollection*,
    void*                  renderer,
    ActorShadowCollection* out,
    void*                  context
) {
    auto* const result = origin(renderer, out, context);
    if (!gFiltersActors.load(std::memory_order_acquire) || !isReplayHudContextActive() || renderer == nullptr
        || result == nullptr || result->begin == result->end) {
        return result;
    }
    auto const position = shadowPositionFn();
    if (position == nullptr) return result;

    auto const& actors =
        *reinterpret_cast<std::vector<Actor*> const*>(static_cast<char const*>(renderer) + ShadowActorListOffset);
    std::vector<Vec3> hidden;
    for (auto* actor : actors) {
        if (actor == nullptr || !isFilteredOut(*actor)) continue;
        Vec3 pos{};
        position(&pos, &actor->getEntityContext());
        hidden.push_back(pos);
    }
    if (hidden.empty()) return result;

    result->end = std::remove_if(result->begin, result->end, [&](ActorShadowEntry const& entry) {
        return std::ranges::any_of(hidden, [&](Vec3 const& pos) {
            return pos.x == entry.pos.x && pos.y == entry.pos.y && pos.z == entry.pos.z;
        });
    });
    return result;
}

LL_TYPE_INSTANCE_HOOK(
    EntityVisibilityEffectsHook,
    ll::memory::HookPriority::Normal,
    ActorRenderDispatcher,
    &ActorRenderDispatcher::renderEffects,
    void,
    BaseActorRenderContext& context,
    Actor&                  actor
) {
    if (isFilteredOut(actor)) return;
    origin(context, actor);
}

LL_TYPE_INSTANCE_HOOK(
    EntityVisibilityNameTagHook,
    ll::memory::HookPriority::Normal,
    ActorRenderDispatcher,
    &ActorRenderDispatcher::extractRenderTextObjects,
    ::std::vector<::NameTagRenderObject>,
    ::Font&              font,
    ::Tessellator&       tessellator,
    ::Actor&             actor,
    ::std::string const& str,
    ::Vec3               camTargetPos,
    float                a,
    ::mce::Color         color
) {
    if (isFilteredOut(actor)) return {};
    return origin(font, tessellator, actor, str, camTargetPos, a, color);
}

// Particles keep simulating while hidden, so turning the toggle off shows the live ones again.
LL_TYPE_STATIC_HOOK(
    ParticleLayerRenderHook,
    ll::memory::HookPriority::Normal,
    ParticleEngine,
    &ParticleEngine::render,
    void,
    ::ScreenContext&                   screenContext,
    ::ParticleLayerRenderObject const& particleState
) {
    if (areReplayParticlesHidden()) return;
    origin(screenContext, particleState);
}

LL_TYPE_INSTANCE_HOOK(
    CustomParticleRenderHook,
    ll::memory::HookPriority::Normal,
    ParticleEngine,
    &ParticleEngine::renderCustomParticles,
    void,
    ::BaseActorRenderContext& renderContext,
    ::Vec3 const&             viewOff,
    float                     minDist
) {
    if (areReplayParticlesHidden()) return;
    origin(renderContext, viewOff, minDist);
}

LL_TYPE_INSTANCE_HOOK(
    ParticleSystemRenderHook,
    ll::memory::HookPriority::Normal,
    ParticleSystemEngine,
    &ParticleSystemEngine::render,
    void,
    ::ScreenContext&            screenContext,
    ::Vec3 const&               cameraTargetPos,
    ::Vec3 const&               cameraPos,
    ::ParticleRenderData const& particleRenderData
) {
    if (areReplayParticlesHidden()) return;
    origin(screenContext, cameraTargetPos, cameraPos, particleRenderData);
}

} // namespace

void hookReplayEntityVisibility(bool enable) {
    static bool basic{}, posRot{}, camera{}, batch{}, shadows{}, effects{}, nameTag{};
    static bool particleLayer{}, customParticles{}, particleSystems{};
    if (enable) {
        if (!basic) basic = EntityVisibilityRenderBasicHook::hook() == 0;
        if (!posRot) posRot = EntityVisibilityRenderPosRotHook::hook() == 0;
        if (!camera) camera = EntityVisibilityRenderCameraHook::hook() == 0;
        if (!batch) batch = EntityVisibilityBatchAddHook::hook() == 0;
        if (!shadows) shadows = EntityShadowExtractHook::hook() == 0;
        if (!effects) effects = EntityVisibilityEffectsHook::hook() == 0;
        if (!nameTag) nameTag = EntityVisibilityNameTagHook::hook() == 0;
        if (!particleLayer) particleLayer = ParticleLayerRenderHook::hook() == 0;
        if (!customParticles) customParticles = CustomParticleRenderHook::hook() == 0;
        if (!particleSystems) particleSystems = ParticleSystemRenderHook::hook() == 0;
        if (!basic || !posRot || !camera || !batch || !shadows || !effects || !nameTag) {
            Playback::getInstance().getSelf().getLogger().warn(
                "Replay entity visibility hooks incomplete (basic={}, posRot={}, camera={}, batch={}, shadows={}, "
                "effects={}, nameTag={})",
                basic,
                posRot,
                camera,
                batch,
                shadows,
                effects,
                nameTag
            );
        }
        if (!particleLayer || !customParticles || !particleSystems) {
            Playback::getInstance().getSelf().getLogger().warn(
                "Replay particle visibility hooks incomplete (layers={}, custom={}, systems={})",
                particleLayer,
                customParticles,
                particleSystems
            );
        }
        return;
    }
    clearEntityVisibility();
    if (particleSystems) particleSystems = !ParticleSystemRenderHook::unhook();
    if (customParticles) customParticles = !CustomParticleRenderHook::unhook();
    if (particleLayer) particleLayer = !ParticleLayerRenderHook::unhook();
    if (nameTag) nameTag = !EntityVisibilityNameTagHook::unhook();
    if (effects) effects = !EntityVisibilityEffectsHook::unhook();
    if (shadows) shadows = !EntityShadowExtractHook::unhook();
    if (batch) batch = !EntityVisibilityBatchAddHook::unhook();
    if (camera) camera = !EntityVisibilityRenderCameraHook::unhook();
    if (posRot) posRot = !EntityVisibilityRenderPosRotHook::unhook();
    if (basic) basic = !EntityVisibilityRenderBasicHook::unhook();
}

void setEntityVisibility(EntityVisibilitySnapshot snapshot) {
    bool const filtersActors = filtersAnyActor(snapshot);
    bool const hideParticles = snapshot.hideParticles;
    if (!filtersActors && !hideParticles) {
        clearEntityVisibility();
        return;
    }
    auto next = std::make_shared<VisibilityState const>(VisibilityState{std::move(snapshot), filtersActors});
    gState.store(std::move(next), std::memory_order_release);
    gFiltersActors.store(filtersActors, std::memory_order_release);
    gHideParticles.store(hideParticles, std::memory_order_release);
}

void clearEntityVisibility() {
    gFiltersActors.store(false, std::memory_order_release);
    gHideParticles.store(false, std::memory_order_release);
    gState.store({}, std::memory_order_release);
}

bool isReplayEntityFilteredOut(Actor const& actor) noexcept {
    if (!gFiltersActors.load(std::memory_order_acquire)) return false;
    auto const state = gState.load(std::memory_order_acquire);
    if (!state || !state->filtersActors) return false;
    if (!isReplayHudContextActive()) return false;
    // The local player is the replay camera, never a replayed entity.
    if (actor.isLocalPlayer()) return false;

    auto const& s = state->snapshot;
    if (!s.hiddenUniqueIds.empty()) {
        if (auto const uniqueId = actor.getEntityContext().tryGetComponent<ActorUniqueIDComponent>()) {
            if (s.hiddenUniqueIds.contains(uniqueId->mActorUniqueID->rawID)) return true;
        }
    }
    return isCategoryHidden(s, actor);
}

bool areReplayParticlesHidden() noexcept {
    return gHideParticles.load(std::memory_order_acquire) && isReplayHudContextActive();
}

EntityFilterCategory replayEntityFilterCategory(Actor const& actor) {
    if (actor.isPlayer()) return EntityFilterCategory::Players;
    auto const type = static_cast<uint32_t>(actor.getEntityTypeId());
    if (type == static_cast<uint32_t>(ActorType::ItemEntity)) return EntityFilterCategory::ItemDrops;
    if (type == static_cast<uint32_t>(ActorType::Experience)) return EntityFilterCategory::XpOrbs;
    if (isProjectileType(type)) return EntityFilterCategory::Projectiles;
    if (type == static_cast<uint32_t>(ActorType::ArmorStand)) return EntityFilterCategory::Other;
    if (actor.hasCategory(ActorCategory::Monster)) return EntityFilterCategory::HostileMobs;
    if (actor.hasCategory(ActorCategory::Mob)) return EntityFilterCategory::PassiveMobs;
    return EntityFilterCategory::Other;
}

} // namespace playback::visuals
