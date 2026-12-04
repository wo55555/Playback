#include "ReplayEntityVisibility.h"

#include "ReplayFirstPersonHandHooks.h"
#include "ReplayHudVisibility.h"
#include "playback/game/AdaptiveHook.h"
#include "playback/game/HookGroup.h"
#include "playback/game/field/FieldAccess.h"
#include "playback/game/sym/GameSymbols.h"
#include "playback/game/sym/SignatureResolve.h"
#include "playback/ports/PlatformHost.h"
#include "playback/profiles/ActiveProfile.h"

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
#include <ranges>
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

template <typename CompT>
[[nodiscard]] int64_t readActorUniqueIdRaw(CompT const& comp) noexcept {
    if constexpr (requires { comp.mActorUniqueID->rawID; }) {
        return comp.mActorUniqueID->rawID;
    } else {
        return comp.mActorUniqueID.rawID;
    }
}

template <typename DispatcherT>
inline constexpr bool kHasRenderBasic = requires {
    static_cast<void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&, bool)>(&DispatcherT::render);
};

template <typename DispatcherT>
inline constexpr bool kHasRenderPosRot = requires {
    static_cast<void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&, ::Vec3 const&, ::Vec2 const&, bool)>(
        &DispatcherT::render
    );
};

template <typename DispatcherT>
inline constexpr bool kHasRenderCamera = requires {
    static_cast<
        void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&, ::Vec3 const&, ::Vec3 const&, ::Vec2 const&, bool)>(
        &DispatcherT::render
    );
};

template <typename DispatcherT>
inline constexpr bool kHasRenderEffects = requires {
    static_cast<void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&)>(&DispatcherT::renderEffects);
};

template <typename DispatcherT>
inline constexpr bool kHasExtractRenderTextObjects = requires {
    static_cast<::std::vector<::NameTagRenderObject> (DispatcherT::*)(
        ::Font&,
        ::Tessellator&,
        ::Actor&,
        ::std::string const&,
        ::Vec3,
        float,
        ::mce::Color
    )>(&DispatcherT::extractRenderTextObjects);
};

template <typename DispatcherT = ::ActorRenderDispatcher>
struct EntityVisibilityRenderBasicHook
: game::MemberHookBase<
      EntityVisibilityRenderBasicHook<DispatcherT>,
      DispatcherT,
      ll::memory::HookPriority::Lowest,
      void(::BaseActorRenderContext&, ::Actor&, bool)> {
    using Fn = void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&, bool);

    static auto identifier() { return static_cast<Fn>(&DispatcherT::render); }

    void detour(::BaseActorRenderContext& context, ::Actor& entity, bool ignoreLighting) {
        if (isFilteredOut(entity)) return;
        this->origin(context, entity, ignoreLighting);
    }
};

template <typename DispatcherT = ::ActorRenderDispatcher>
struct EntityVisibilityRenderPosRotHook
: game::MemberHookBase<
      EntityVisibilityRenderPosRotHook<DispatcherT>,
      DispatcherT,
      ll::memory::HookPriority::Lowest,
      void(::BaseActorRenderContext&, ::Actor&, ::Vec3 const&, ::Vec2 const&, bool)> {
    using Fn = void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&, ::Vec3 const&, ::Vec2 const&, bool);

    static auto identifier() { return static_cast<Fn>(&DispatcherT::render); }

    void detour(
        ::BaseActorRenderContext& context,
        ::Actor&                  entity,
        ::Vec3 const&             pos,
        ::Vec2 const&             rot,
        bool                      ignoreLighting
    ) {
        if (isFilteredOut(entity)) return;
        this->origin(context, entity, pos, rot, ignoreLighting);
    }
};

template <typename DispatcherT = ::ActorRenderDispatcher>
struct EntityVisibilityRenderCameraHook
: game::MemberHookBase<
      EntityVisibilityRenderCameraHook<DispatcherT>,
      DispatcherT,
      ll::memory::HookPriority::Lowest,
      void(::BaseActorRenderContext&, ::Actor&, ::Vec3 const&, ::Vec3 const&, ::Vec2 const&, bool)> {
    using Fn =
        void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&, ::Vec3 const&, ::Vec3 const&, ::Vec2 const&, bool);

    static auto identifier() { return static_cast<Fn>(&DispatcherT::render); }

    void detour(
        ::BaseActorRenderContext& context,
        ::Actor&                  entity,
        ::Vec3 const&             cameraTargetPos,
        ::Vec3 const&             pos,
        ::Vec2 const&             rot,
        bool                      ignoreLighting
    ) {
        if (isFilteredOut(entity)) return;
        this->origin(context, entity, cameraTargetPos, pos, rot, ignoreLighting);
    }
};

template <typename Tag = void>
struct EntityVisibilityBatchAddHook
: game::StaticHookBase<
      EntityVisibilityBatchAddHook<Tag>,
      ll::memory::HookPriority::Normal,
      bool(void*, ::Actor&, void*, bool)> {
    static uintptr_t identifier() { return game::sig::resolveSignature(game::sig::keys::ActorBatchAdd); }

    static bool detour(void* batch, ::Actor& actor, void* key, bool flag) {
        if (isFilteredOut(actor)) return false;
        return EntityVisibilityBatchAddHook::origin(batch, actor, key, flag);
    }
};

struct ActorShadowEntry {
    uint8_t flag;
    ::Vec3  pos;
    float   radius;
};
static_assert(sizeof(ActorShadowEntry) == 20);

struct ActorShadowCollection {
    void*             header[2];
    ActorShadowEntry* begin;
    ActorShadowEntry* end;
    ActorShadowEntry* capacity;
};

using ShadowPositionFn = ::Vec3* (*)(::Vec3*, ::EntityContext const*);

[[nodiscard]] ShadowPositionFn shadowPositionFn() {
    static ShadowPositionFn const fn =
        reinterpret_cast<ShadowPositionFn>(game::sig::resolveSignature(game::sig::keys::EntityShadowPosition));
    return fn;
}

// Blob shadows are collected for every rendered actor in one pass, separate from the body render
// hooks above. Each entry only carries the position the pass computed for its actor, so hidden
// actors' entries are dropped by recomputing that same position.
template <typename Tag = void>
struct EntityShadowExtractHook
: game::StaticHookBase<
      EntityShadowExtractHook<Tag>,
      ll::memory::HookPriority::Normal,
      ActorShadowCollection*(void*, ActorShadowCollection*, void*)> {
    static uintptr_t identifier() { return game::sig::resolveSignature(game::sig::keys::EntityShadowExtract); }

    static ActorShadowCollection* detour(void* renderer, ActorShadowCollection* out, void* context) {
        auto* const result = EntityShadowExtractHook::origin(renderer, out, context);
        if (!gFiltersActors.load(std::memory_order_acquire) || !isReplayHudContextActive() || renderer == nullptr
            || result == nullptr || result->begin == result->end) {
            return result;
        }
        auto const position = shadowPositionFn();
        auto const offset   = game::field::offsetOf("renderer.shadow_actor_list");
        if (position == nullptr || !offset.has_value()) return result;

        auto const&         actors = game::field::atOffset<std::vector<::Actor*>>(
            static_cast<void const*>(renderer),
            *offset
        );
        std::vector<::Vec3> hidden;
        for (auto* actor : actors) {
            if (actor == nullptr || !isFilteredOut(*actor)) continue;
            ::Vec3 pos{};
            position(&pos, &actor->getEntityContext());
            hidden.push_back(pos);
        }
        if (hidden.empty()) return result;

        result->end = std::remove_if(result->begin, result->end, [&](ActorShadowEntry const& entry) {
            return std::ranges::any_of(hidden, [&](::Vec3 const& pos) {
                return pos.x == entry.pos.x && pos.y == entry.pos.y && pos.z == entry.pos.z;
            });
        });
        return result;
    }
};

template <typename DispatcherT = ::ActorRenderDispatcher>
struct EntityVisibilityEffectsHook
: game::MemberHookBase<
      EntityVisibilityEffectsHook<DispatcherT>,
      DispatcherT,
      ll::memory::HookPriority::Normal,
      void(::BaseActorRenderContext&, ::Actor&)> {
    using Fn = void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&);

    static auto identifier() { return static_cast<Fn>(&DispatcherT::renderEffects); }

    void detour(::BaseActorRenderContext& context, ::Actor& actor) {
        if (isFilteredOut(actor)) return;
        this->origin(context, actor);
    }
};

template <typename DispatcherT = ::ActorRenderDispatcher>
struct EntityVisibilityNameTagHook
: game::MemberHookBase<
      EntityVisibilityNameTagHook<DispatcherT>,
      DispatcherT,
      ll::memory::HookPriority::Normal,
      ::std::vector<::NameTagRenderObject>(
          ::Font&,
          ::Tessellator&,
          ::Actor&,
          ::std::string const&,
          ::Vec3,
          float,
          ::mce::Color
      )> {
    using Fn = ::std::vector<::NameTagRenderObject> (DispatcherT::*)(
        ::Font&,
        ::Tessellator&,
        ::Actor&,
        ::std::string const&,
        ::Vec3,
        float,
        ::mce::Color
    );

    static auto identifier() { return static_cast<Fn>(&DispatcherT::extractRenderTextObjects); }

    ::std::vector<::NameTagRenderObject> detour(
        ::Font&              font,
        ::Tessellator&       tessellator,
        ::Actor&             actor,
        ::std::string const& str,
        ::Vec3               camTargetPos,
        float                a,
        ::mce::Color         color
    ) {
        if (isFilteredOut(actor)) return {};
        return this->origin(font, tessellator, actor, str, camTargetPos, a, color);
    }
};

template <typename T>
inline constexpr bool kIsVoidFnPtr = false;

template <typename C, typename... Args>
inline constexpr bool kIsVoidFnPtr<void (C::*)(Args...)> = true;

template <typename C, typename... Args>
inline constexpr bool kIsVoidFnPtr<void (C::*)(Args...) const> = true;

template <typename... Args>
inline constexpr bool kIsVoidFnPtr<void (*)(Args...)> = true;

// Particles keep simulating while hidden, so turning the toggle off shows the live ones again.
template <typename ClassT, typename FnPtr, typename Tag>
struct ParticleSkipHook;

template <typename ClassT, typename Tag, typename... Args>
struct ParticleSkipHook<ClassT, void (ClassT::*)(Args...), Tag>
: game::MemberHookBase<
      ParticleSkipHook<ClassT, void (ClassT::*)(Args...), Tag>,
      ClassT,
      ll::memory::HookPriority::Normal,
      void(Args...)> {
    static auto identifier() { return Tag::fnPtr(); }

    void detour(Args... args) {
        if (areReplayParticlesHidden()) return;
        this->origin(std::forward<Args>(args)...);
    }
};

template <typename ClassT, typename Tag, typename... Args>
struct ParticleSkipHook<ClassT, void (ClassT::*)(Args...) const, Tag>
: game::MemberHookBase<
      ParticleSkipHook<ClassT, void (ClassT::*)(Args...) const, Tag>,
      ClassT,
      ll::memory::HookPriority::Normal,
      void(Args...) const> {
    static auto identifier() { return Tag::fnPtr(); }

    void detour(Args... args) const {
        if (areReplayParticlesHidden()) return;
        this->origin(std::forward<Args>(args)...);
    }
};

template <typename ClassT, typename Tag, typename... Args>
struct ParticleSkipHook<ClassT, void (*)(Args...), Tag>
: game::StaticHookBase<
      ParticleSkipHook<ClassT, void (*)(Args...), Tag>,
      ll::memory::HookPriority::Normal,
      void(Args...)> {
    static auto identifier() { return Tag::fnPtr(); }

    static void detour(Args... args) {
        if (areReplayParticlesHidden()) return;
        ParticleSkipHook::origin(std::forward<Args>(args)...);
    }
};

template <typename EngineT>
struct ParticleLayerRenderTag {
    static auto fnPtr() { return &EngineT::render; }
};

template <typename EngineT>
struct CustomParticleRenderTag {
    static auto fnPtr() { return &EngineT::renderCustomParticles; }
};

template <typename SystemEngineT>
struct ParticleSystemRenderTag {
    static auto fnPtr() { return &SystemEngineT::render; }
};

template <typename EngineT>
concept HasParticleLayerRender = requires {
    &EngineT::render;
    requires kIsVoidFnPtr<decltype(&EngineT::render)>;
};

template <typename EngineT>
concept HasCustomParticleRender = requires {
    &EngineT::renderCustomParticles;
    requires kIsVoidFnPtr<decltype(&EngineT::renderCustomParticles)>;
};

template <typename SystemEngineT>
concept HasParticleSystemRender = requires {
    &SystemEngineT::render;
    requires kIsVoidFnPtr<decltype(&SystemEngineT::render)>;
};

template <
    typename DispatcherT   = ::ActorRenderDispatcher,
    typename EngineT       = ::ParticleEngine,
    typename SystemEngineT = ::ParticleSystemEngine>
game::HookGroup buildEntityVisibilityHooks() {
    std::vector<game::HookSlot> slots;
    if constexpr (kHasRenderBasic<DispatcherT>) {
        slots.push_back(game::makeHookSlot<EntityVisibilityRenderBasicHook<DispatcherT>>(
            "ActorRenderDispatcher::render(basic)"
        ));
    }
    if constexpr (kHasRenderPosRot<DispatcherT>) {
        slots.push_back(game::makeHookSlot<EntityVisibilityRenderPosRotHook<DispatcherT>>(
            "ActorRenderDispatcher::render(posRot)"
        ));
    }
    if constexpr (kHasRenderCamera<DispatcherT>) {
        slots.push_back(game::makeHookSlot<EntityVisibilityRenderCameraHook<DispatcherT>>(
            "ActorRenderDispatcher::render(camera)"
        ));
    }
    if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::ActorBatchAdd)) {
        slots.push_back(game::makeHookSlot<EntityVisibilityBatchAddHook<>>("actor render batch add"));
    }
    if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::EntityShadowExtract)
                  && profiles::kActiveProfile.hasSignature(game::sig::keys::EntityShadowPosition)
                  && profiles::kActiveProfile.hasField("renderer.shadow_actor_list")) {
        slots.push_back(game::makeHookSlot<EntityShadowExtractHook<>>("actor shadow extract"));
    }
    if constexpr (profiles::kActiveProfile.quirks.actorRenderEffectsExported && kHasRenderEffects<DispatcherT>) {
        slots.push_back(
            game::makeHookSlot<EntityVisibilityEffectsHook<DispatcherT>>("ActorRenderDispatcher::renderEffects")
        );
    }
    if constexpr (kHasExtractRenderTextObjects<DispatcherT>) {
        slots.push_back(game::makeHookSlot<EntityVisibilityNameTagHook<DispatcherT>>(
            "ActorRenderDispatcher::extractRenderTextObjects"
        ));
    }
    if constexpr (HasParticleLayerRender<EngineT>) {
        using Hook = ParticleSkipHook<EngineT, decltype(&EngineT::render), ParticleLayerRenderTag<EngineT>>;
        slots.push_back(game::makeHookSlot<Hook>("ParticleEngine::render"));
    }
    if constexpr (HasCustomParticleRender<EngineT>) {
        using Hook =
            ParticleSkipHook<EngineT, decltype(&EngineT::renderCustomParticles), CustomParticleRenderTag<EngineT>>;
        slots.push_back(game::makeHookSlot<Hook>("ParticleEngine::renderCustomParticles"));
    }
    if constexpr (HasParticleSystemRender<SystemEngineT>) {
        using Hook =
            ParticleSkipHook<SystemEngineT, decltype(&SystemEngineT::render), ParticleSystemRenderTag<SystemEngineT>>;
        slots.push_back(game::makeHookSlot<Hook>("ParticleSystemEngine::render"));
    }
    return game::HookGroup{std::move(slots)};
}

} // namespace

void hookReplayEntityVisibility(bool enable) {
    static game::HookGroup hooks = buildEntityVisibilityHooks();
    if (enable) {
        if (!hooks.installAll("Replay entity visibility")) {
            ports::logWarn("Replay entity visibility hooks incomplete");
        }
        return;
    }
    clearEntityVisibility();
    hooks.uninstall();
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
            if (s.hiddenUniqueIds.contains(readActorUniqueIdRaw(*uniqueId))) return true;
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
