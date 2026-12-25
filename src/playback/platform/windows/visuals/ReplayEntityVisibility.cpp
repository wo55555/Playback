#include "playback/visuals/ReplayEntityVisibility.h"

#include "playback/platform/windows/game/sym/GameSymbols.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/sym/SignatureResolve.h"
#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"
#include "playback/platform/windows/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/utils/Log.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include "mc/client/gui/Font.h"
#include "mc/client/gui/screens/ScreenContext.h"
#include "mc/client/particle/ParticleEngine.h"
#include "mc/client/particlesystem/particle/ParticleSystemEngine.h"
#include "mc/client/renderer/BaseActorRenderContext.h"
#include "mc/client/renderer/Tessellator.h"
#include "mc/client/renderer/actor/ActorRenderDispatcher.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/deps/core/math/Color.h"
#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/deps/minecraft_renderer/objects/ActorShadowRenderObject.h"
#include "mc/deps/minecraft_renderer/objects/ActorShadowRenderObjectCollection.h"
#include "mc/deps/minecraft_renderer/objects/NameTagRenderObject.h"
#include "mc/entity/components/ActorUniqueIDComponent.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorCategory.h"

#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace playback::visuals {

namespace {

std::atomic_bool gParticleHooksInstalled{};

struct VisibilityState {
    EntityVisibilitySnapshot snapshot;
    bool                     filtersActors{};
};

std::atomic<std::shared_ptr<VisibilityState const>> gState;
// Mirrors gState so the per-actor check can skip the shared_ptr load when nothing is hidden.
std::atomic_bool gFiltersActors{false};
std::atomic_bool gHideParticles{false};

template <typename CompT>
[[nodiscard]] int64_t readActorUniqueIdRaw(CompT const& comp) noexcept {
    if constexpr (requires { comp.mActorUniqueID->rawID; }) {
        return comp.mActorUniqueID->rawID;
    } else {
        return comp.mActorUniqueID.rawID;
    }
}

template <typename DispatcherT>
inline constexpr bool kHasRenderBasic =
    requires { static_cast<void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&, bool)>(&DispatcherT::render); };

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
inline constexpr bool kHasRenderEffects =
    requires { static_cast<void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&)>(&DispatcherT::renderEffects); };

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
struct EntityVisibilityRenderBasicHook : game::MemberHookBase<
                                             EntityVisibilityRenderBasicHook<DispatcherT>,
                                             DispatcherT,
                                             ll::memory::HookPriority::Lowest,
                                             void(::BaseActorRenderContext&, ::Actor&, bool)> {
    using Fn = void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&, bool);

    static auto identifier() { return static_cast<Fn>(&DispatcherT::render); }

    void detour(::BaseActorRenderContext& context, ::Actor& entity, bool ignoreLighting) {
        if (isReplayEntityFilteredOut(entity)) return;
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
        if (isReplayEntityFilteredOut(entity)) return;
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
        if (isReplayEntityFilteredOut(entity)) return;
        this->origin(context, entity, cameraTargetPos, pos, rot, ignoreLighting);
    }
};

template <typename Tag = void>
struct EntityVisibilityBatchAddHook : game::StaticHookBase<
                                          EntityVisibilityBatchAddHook<Tag>,
                                          ll::memory::HookPriority::Normal,
                                          bool(void*, ::Actor&, void*, bool)> {
    static uintptr_t identifier() { return game::sig::resolveSignature(game::sig::keys::ActorBatchAdd); }

    static bool detour(void* batch, ::Actor& actor, void* key, bool flag) {
        if (isReplayEntityFilteredOut(actor)) return false;
        return EntityVisibilityBatchAddHook::origin(batch, actor, key, flag);
    }
};

template <typename RendererT>
concept HasSdkEntityShadowExtract =
    requires(RendererT const& renderer, ::ScreenContext& screenContext, ::EntityContext const& entity, float alpha) {
        { renderer._extractEntityShadows(screenContext) } -> std::same_as<::ActorShadowRenderObjectCollection>;
        { RendererT::getActorShadowPosition(entity, alpha) } -> std::same_as<::Vec3>;
        renderer.mActorRenderQueue.get();
    };

// Blob shadows are collected for every rendered actor in one pass, separate from the body render
// hooks above. Each entry only carries the position the pass computed for its actor, so hidden
// actors' entries are dropped by recomputing that same position.
// On Win64, forward the hidden return-slot pointer directly to avoid invoking copy/move ctors on
// ActorShadowRenderObjectCollection.
template <typename RendererT = ::LevelRendererPlayer>
struct EntityShadowExtractHook
: game::MemberHookBase<
      EntityShadowExtractHook<RendererT>,
      RendererT,
      ll::memory::HookPriority::Normal,
      ::ActorShadowRenderObjectCollection*(::ActorShadowRenderObjectCollection*, ::ScreenContext&) const> {
    static auto identifier() { return ll::memory::unchecked(&RendererT::_extractEntityShadows); }

    ::ActorShadowRenderObjectCollection*
    detour(::ActorShadowRenderObjectCollection* out, ::ScreenContext& screenContext) const {
        auto* const result = this->origin(out, screenContext);
        if (!result || isReplayFirstPersonHandPass()) return result;
        if (!replayHiddenActorInScope()
            && (!gFiltersActors.load(std::memory_order_acquire) || !isReplayHudContextActive())) {
            return result;
        }
        auto& shadows = result->mEntityShadows.get();
        if (shadows.empty()) return result;

        float const         alpha = static_cast<float>(screenContext.a);
        std::vector<::Vec3> hidden;
        for (auto const& [actorPtr, _] : this->mActorRenderQueue.get()) {
            auto* actor = actorPtr.get();
            if (actor == nullptr || !isReplayEntityFilteredOut(*actor)) continue;
            auto const& ctx = actor->getEntityContext();
            hidden.push_back(RendererT::getActorShadowPosition(ctx, alpha));
            if (alpha != 0.0f) {
                hidden.push_back(RendererT::getActorShadowPosition(ctx, 0.0f));
            }
        }
        if (hidden.empty()) return result;

        auto const newEnd = std::remove_if(shadows.begin(), shadows.end(), [&](::ActorShadowRenderObject const& entry) {
            return std::ranges::any_of(hidden, [&](::Vec3 const& pos) {
                return pos.x == entry.mPos->x && pos.y == entry.mPos->y && pos.z == entry.mPos->z;
            });
        });
        shadows.erase(newEnd, shadows.end());
        return result;
    }
};

template <typename DispatcherT = ::ActorRenderDispatcher>
struct EntityVisibilityEffectsHook : game::MemberHookBase<
                                         EntityVisibilityEffectsHook<DispatcherT>,
                                         DispatcherT,
                                         ll::memory::HookPriority::Normal,
                                         void(::BaseActorRenderContext&, ::Actor&)> {
    using Fn = void (DispatcherT::*)(::BaseActorRenderContext&, ::Actor&);

    static auto identifier() { return static_cast<Fn>(&DispatcherT::renderEffects); }

    void detour(::BaseActorRenderContext& context, ::Actor& actor) {
        if (isReplayEntityFilteredOut(actor)) return;
        this->origin(context, actor);
    }
};

template <typename Tag = void>
struct EntityVisibilityEffectsSigHook : game::StaticHookBase<
                                            EntityVisibilityEffectsSigHook<Tag>,
                                            ll::memory::HookPriority::Normal,
                                            void(void*, ::BaseActorRenderContext&, ::Actor&)> {
    static uintptr_t identifier() { return game::sig::resolveSignature(game::sig::keys::ActorRenderEffects); }

    static void detour(void* self, ::BaseActorRenderContext& context, ::Actor& actor) {
        if (isReplayEntityFilteredOut(actor)) return;
        EntityVisibilityEffectsSigHook::origin(self, context, actor);
    }
};

template <typename DispatcherT = ::ActorRenderDispatcher>
struct EntityVisibilityNameTagHook : game::MemberHookBase<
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
        if (isReplayEntityFilteredOut(actor)) return {};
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
struct ParticleSkipHook<ClassT, void (*)(Args...), Tag> : game::StaticHookBase<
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

// Failed removals stay marked installed so teardown can retry them.
struct VisibilityHookSlot {
    char const* name;
    bool (*setEnabled)(bool);
    bool installed{};
};

template <typename Hook>
VisibilityHookSlot makeVisibilitySlot(char const* name) {
    return {name, [](bool enable) { return enable ? Hook::hook() == 0 : Hook::unhook(); }};
}

bool setVisibilityHooks(std::vector<VisibilityHookSlot>& slots, bool enable) {
    bool success = !enable || !slots.empty();
    auto apply   = [&](VisibilityHookSlot& slot) {
        if (slot.installed == enable) return;
        if (slot.setEnabled(enable)) {
            slot.installed = enable;
        } else {
            log::warn(game::activeContext(), "Replay visibility: failed to {} {}", enable ? "hook" : "unhook", slot.name);
            success = false;
        }
    };
    if (enable) {
        std::ranges::for_each(slots, apply);
    } else {
        std::ranges::for_each(slots | std::views::reverse, apply);
    }
    return success;
}

template <typename DispatcherT = ::ActorRenderDispatcher>
std::vector<VisibilityHookSlot> buildEntityVisibilityHooks() {
    std::vector<VisibilityHookSlot> slots;
    if constexpr (kHasRenderBasic<DispatcherT>) {
        slots.push_back(
            makeVisibilitySlot<EntityVisibilityRenderBasicHook<DispatcherT>>("ActorRenderDispatcher::render(basic)")
        );
    }
    if constexpr (kHasRenderPosRot<DispatcherT>) {
        slots.push_back(
            makeVisibilitySlot<EntityVisibilityRenderPosRotHook<DispatcherT>>("ActorRenderDispatcher::render(posRot)")
        );
    }
    if constexpr (kHasRenderCamera<DispatcherT>) {
        slots.push_back(
            makeVisibilitySlot<EntityVisibilityRenderCameraHook<DispatcherT>>("ActorRenderDispatcher::render(camera)")
        );
    }
    if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::ActorBatchAdd)) {
        slots.push_back(makeVisibilitySlot<EntityVisibilityBatchAddHook<>>("actor render batch add"));
    }
    if constexpr (HasSdkEntityShadowExtract<::LevelRendererPlayer>) {
        slots.push_back(
            makeVisibilitySlot<EntityShadowExtractHook<::LevelRendererPlayer>>(
                "LevelRendererPlayer::_extractEntityShadows"
            )
        );
    }
    if constexpr (profiles::kActiveProfile.quirks.actorRenderEffectsExported && kHasRenderEffects<DispatcherT>) {
        slots.push_back(
            makeVisibilitySlot<EntityVisibilityEffectsHook<DispatcherT>>("ActorRenderDispatcher::renderEffects")
        );
    } else if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::ActorRenderEffects)) {
        slots.push_back(
            makeVisibilitySlot<EntityVisibilityEffectsSigHook<>>("ActorRenderDispatcher::renderEffects (sig)")
        );
    }
    if constexpr (kHasExtractRenderTextObjects<DispatcherT>) {
        slots.push_back(
            makeVisibilitySlot<EntityVisibilityNameTagHook<DispatcherT>>(
                "ActorRenderDispatcher::extractRenderTextObjects"
            )
        );
    }
    return slots;
}

template <typename EngineT = ::ParticleEngine, typename SystemEngineT = ::ParticleSystemEngine>
std::vector<VisibilityHookSlot> buildParticleHooks() {
    std::vector<VisibilityHookSlot> slots;
    if constexpr (HasParticleLayerRender<EngineT>) {
        using Hook = ParticleSkipHook<EngineT, decltype(&EngineT::render), ParticleLayerRenderTag<EngineT>>;
        slots.push_back(makeVisibilitySlot<Hook>("ParticleEngine::render"));
    }
    if constexpr (HasCustomParticleRender<EngineT>) {
        using Hook =
            ParticleSkipHook<EngineT, decltype(&EngineT::renderCustomParticles), CustomParticleRenderTag<EngineT>>;
        slots.push_back(makeVisibilitySlot<Hook>("ParticleEngine::renderCustomParticles"));
    }
    if constexpr (HasParticleSystemRender<SystemEngineT>) {
        using Hook =
            ParticleSkipHook<SystemEngineT, decltype(&SystemEngineT::render), ParticleSystemRenderTag<SystemEngineT>>;
        slots.push_back(makeVisibilitySlot<Hook>("ParticleSystemEngine::render"));
    }
    return slots;
}

} // namespace

bool tryHookReplayEntityVisibility(bool enable) {
    static auto hooks     = buildEntityVisibilityHooks();
    static auto particles = buildParticleHooks();
    if (enable) {
        bool const entitiesOk  = setVisibilityHooks(hooks, true);
        bool const particlesOk = setVisibilityHooks(particles, true);
        gParticleHooksInstalled.store(particlesOk, std::memory_order_release);
        return entitiesOk && particlesOk;
    }
    clearEntityVisibility();
    gParticleHooksInstalled.store(false, std::memory_order_release);
    bool const particlesOk = setVisibilityHooks(particles, false);
    bool const entitiesOk  = setVisibilityHooks(hooks, false);
    return particlesOk && entitiesOk;
}

void hookReplayEntityVisibility(bool enable) {
    if (!tryHookReplayEntityVisibility(enable)) {
        log::warn(game::activeContext(), "Replay entity visibility hooks incomplete (enable={})", enable);
    }
}

bool isReplayParticleHideHooked() noexcept { return gParticleHooksInstalled.load(std::memory_order_acquire); }

void setEntityVisibility(EntityVisibilitySnapshot snapshot) {
    bool const filtersActors = core::replay::filtersAnyActor(snapshot);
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
    bool const filtersActors = gFiltersActors.load(std::memory_order_acquire);
    // Subject hiding can be active without editor filters (gFiltersActors == false).
    if (!filtersActors && !isReplaySubjectViewDriven() && !replayHiddenActorInScope()) return false;
    // The hand pass draws the camera's arm. Subject hiding also applies without a pose scope or editor filters.
    if (isReplayFirstPersonHandPass()) return false;
    if (isReplayEntityHiddenInScope(actor)) return true;
    if (!filtersActors) return false;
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
    bool const isPlayer = actor.isPlayer();
    return core::replay::isEntityCategoryHidden(
        s,
        isPlayer,
        isPlayer && s.hideSpectators && actor.isSpectator(),
        isPlayer ? EntityFilterCategory::Players : replayEntityFilterCategory(actor)
    );
}

bool areReplayParticlesHidden() noexcept {
    return gHideParticles.load(std::memory_order_acquire) && isReplayHudContextActive();
}

EntityFilterCategory replayEntityFilterCategory(Actor const& actor) {
    uint32_t categories = 0u;
    if (actor.hasCategory(ActorCategory::Monster)) {
        categories |= core::replay::kActorCategoryMonster;
    }
    if (actor.hasCategory(ActorCategory::Mob)) {
        categories |= core::replay::kActorCategoryMob;
    }
    return core::replay::classifyEntityFilterCategory(
        actor.isPlayer(),
        static_cast<uint32_t>(actor.getEntityTypeId()),
        categories
    );
}

} // namespace playback::visuals
