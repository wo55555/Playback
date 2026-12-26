#include "playback/platform/windows/visuals/ReplaySubjectHideHooks.h"

#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/utils/Log.h"
#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/renderer/BaseActorRenderContext.h"
#include "mc/client/renderer/actor/ActorRenderDispatcher.h"
#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/world/actor/Actor.h"

#include <atomic>
#include <chrono>
#include <mutex>

namespace playback::visuals {

namespace {

using RenderBasic = void (ActorRenderDispatcher::*)(BaseActorRenderContext&, Actor&, bool);
using RenderCamera =
    void (ActorRenderDispatcher::*)(BaseActorRenderContext&, Actor&, Vec3 const&, Vec3 const&, Vec2 const&, bool);

bool shouldHideReplaySubject(Actor& entity) {
    return isSubjectHideHooksInstalled() && !isReplayFirstPersonHandPass() && isReplayEntityHiddenInScope(entity);
}

template <typename T>
inline constexpr bool kHasRenderPosRot =
    requires { static_cast<void (T::*)(BaseActorRenderContext&, Actor&, Vec3 const&, Vec2 const&, bool)>(&T::render); };

LL_TYPE_INSTANCE_HOOK(
    SubjectHideRenderBasicHook,
    ll::memory::HookPriority::Lowest,
    ActorRenderDispatcher,
    static_cast<RenderBasic>(&ActorRenderDispatcher::render),
    void,
    BaseActorRenderContext& context,
    Actor&                  entity,
    bool                    ignoreLighting
) {
    if (shouldHideReplaySubject(entity)) return;
    origin(context, entity, ignoreLighting);
}

template <typename T = ActorRenderDispatcher>
struct SubjectHideRenderPosRotHook : game::MemberHookBase<
                                         SubjectHideRenderPosRotHook<T>,
                                         T,
                                         ll::memory::HookPriority::Lowest,
                                         void(BaseActorRenderContext&, Actor&, Vec3 const&, Vec2 const&, bool)> {
    using Fn = void (T::*)(BaseActorRenderContext&, Actor&, Vec3 const&, Vec2 const&, bool);

    static Fn identifier() { return static_cast<Fn>(&T::render); }

    void detour(BaseActorRenderContext& context, Actor& entity, Vec3 const& pos, Vec2 const& rot, bool ignoreLighting) {
        if (shouldHideReplaySubject(entity)) return;
        this->origin(context, entity, pos, rot, ignoreLighting);
    }
};

LL_TYPE_INSTANCE_HOOK(
    SubjectHideRenderCameraHook,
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
    if (shouldHideReplaySubject(entity)) return;
    origin(context, entity, cameraTargetPos, pos, rot, ignoreLighting);
}

std::atomic<bool> gSubjectHideInstalled{false};
std::mutex        gSubjectHideMutex;
uint8_t           gOwners{};
bool              gBasic{}, gPosRot{}, gCamera{};

// Keep failed removals tracked but inert so a retry never double-hooks a target.
bool removeSubjectHideHooks() {
    gSubjectHideInstalled.store(false, std::memory_order_release);
    if (gCamera) gCamera = !SubjectHideRenderCameraHook::unhook();
    if constexpr (kHasRenderPosRot<ActorRenderDispatcher>) {
        if (gPosRot) gPosRot = !SubjectHideRenderPosRotHook<>::unhook();
    }
    if (gBasic) gBasic = !SubjectHideRenderBasicHook::unhook();
    if (gBasic || gPosRot || gCamera) {
        log::error(game::activeContext(), "Unable to remove all replay subject hide hooks");
        return false;
    }
    return true;
}

} // namespace

bool canHookReplaySubjectHide() noexcept {
    if (isSubjectHideHooksInstalled()) return true;
    try {
        if (ll::memory::resolveIdentifier(static_cast<RenderBasic>(&ActorRenderDispatcher::render)) == nullptr) {
            return false;
        }
        if constexpr (kHasRenderPosRot<ActorRenderDispatcher>) {
            if (ll::memory::resolveIdentifier(SubjectHideRenderPosRotHook<>::identifier()) == nullptr) {
                return false;
            }
        }
        return ll::memory::resolveIdentifier(static_cast<RenderCamera>(&ActorRenderDispatcher::render)) != nullptr;
    } catch (...) {
        return false;
    }
}

bool isSubjectHideHooksInstalled() noexcept { return gSubjectHideInstalled.load(std::memory_order_acquire); }

bool hookReplaySubjectHide(bool enable, SubjectHideReason owner) {
    std::lock_guard lock(gSubjectHideMutex);
    auto const bit = static_cast<uint8_t>(owner);
    if (!enable) {
        gOwners &= static_cast<uint8_t>(~bit);
        return gOwners != 0 || removeSubjectHideHooks();
    }

    if (!isSubjectHideHooksInstalled()) {
        if ((gBasic || gPosRot || gCamera) && !removeSubjectHideHooks()) return false;
        auto const begin = std::chrono::steady_clock::now();
        gBasic           = SubjectHideRenderBasicHook::hook() == 0;
        if constexpr (kHasRenderPosRot<ActorRenderDispatcher>) {
            gPosRot = gBasic && SubjectHideRenderPosRotHook<>::hook() == 0;
        }
        gCamera =
            gBasic && (!kHasRenderPosRot<ActorRenderDispatcher> || gPosRot) && SubjectHideRenderCameraHook::hook() == 0;
        if (!gCamera) {
            removeSubjectHideHooks();
            log::warn(game::activeContext(), "Unable to install all replay subject hide hooks");
            return false;
        }
        log::debug(
            game::activeContext(),
            "Replay subject hide hooks installed in {} ms",
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count()
        );
    }
    gOwners |= bit;
    gSubjectHideInstalled.store(true, std::memory_order_release);
    return true;
}

} // namespace playback::visuals
