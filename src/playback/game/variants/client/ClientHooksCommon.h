#pragma once

// Private implementation header shared by the per-version ClientHooks*.cpp translation units.
// Exactly one ClientHooks*.cpp file is compiled per target.

#include "playback/game/variants/client/ClientHooksVariant.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/deps/minecraft_renderer/objects/ViewRenderObject.h"

#include <atomic>
#include <numbers>
#include <optional>

namespace playback::game::variants {

namespace detail {

constexpr float kRadiansPerDegree = std::numbers::pi_v<float> / 180.0f;

inline std::atomic<void (*)()>                                                gClientBeforeUpdate{nullptr};
inline std::atomic<void (*)(::ClientInstance&, bool)>                         gClientAfterUpdate{nullptr};
inline std::atomic<TimerAfterAdvanceTimeCallback>                             gTimerAfterAdvanceTime{nullptr};
inline std::atomic<ActorRenderShouldHideCallback>                             gActorRenderPosRotHide{nullptr};
inline std::atomic<FovWithoutGameplayOverrideCallback>                        gFovWithoutGameplayOverride{nullptr};
inline std::atomic<void (*)(::LevelRendererPlayer&)>                          gViewRenderObjectBefore{nullptr};
inline std::atomic<void (*)(::LevelRendererPlayer&, ::ViewRenderObject*)>     gViewRenderObjectAfter{nullptr};

[[nodiscard]] inline ClientUpdateCallbacks loadClientUpdateCallbacks() noexcept {
    return ClientUpdateCallbacks{
        gClientBeforeUpdate.load(std::memory_order_acquire),
        gClientAfterUpdate.load(std::memory_order_acquire),
    };
}

inline void runTimerAfterAdvanceTime(::Timer& timer) {
    if (auto const cb = gTimerAfterAdvanceTime.load(std::memory_order_acquire)) cb(timer);
}

[[nodiscard]] inline bool shouldHideActorRenderPosRot(::Actor& entity) {
    auto const cb = gActorRenderPosRotHide.load(std::memory_order_acquire);
    return cb && cb(entity);
}

[[nodiscard]] inline std::optional<float> resolveFovWithoutGameplayDegrees() {
    if (auto const cb = gFovWithoutGameplayOverride.load(std::memory_order_acquire)) return cb();
    return std::nullopt;
}

[[nodiscard]] inline std::optional<float> resolveFovWithoutGameplayRadians() {
    if (auto const degrees = resolveFovWithoutGameplayDegrees()) {
        return std::optional<float>{*degrees * kRadiansPerDegree};
    }
    return std::nullopt;
}

[[nodiscard]] inline ViewRenderObjectCallbacks loadViewRenderObjectCallbacks() noexcept {
    return ViewRenderObjectCallbacks{
        gViewRenderObjectBefore.load(std::memory_order_acquire),
        gViewRenderObjectAfter.load(std::memory_order_acquire),
    };
}

} // namespace detail

#define PLAYBACK_DEFINE_CLIENT_HOOK_CALLBACK_SETTERS()                                                                 \
    void setClientUpdateCallbacks(ClientUpdateCallbacks callbacks) noexcept {                                          \
        detail::gClientBeforeUpdate.store(callbacks.beforeUpdate, std::memory_order_release);                          \
        detail::gClientAfterUpdate.store(callbacks.afterUpdate, std::memory_order_release);                            \
    }                                                                                                                  \
    void setTimerAfterAdvanceTimeCallback(TimerAfterAdvanceTimeCallback callback) noexcept {                           \
        detail::gTimerAfterAdvanceTime.store(callback, std::memory_order_release);                                     \
    }                                                                                                                  \
    void setActorRenderPosRotHideCallback(ActorRenderShouldHideCallback callback) noexcept {                           \
        detail::gActorRenderPosRotHide.store(callback, std::memory_order_release);                                     \
    }                                                                                                                  \
    void setFovWithoutGameplayOverrideCallback(FovWithoutGameplayOverrideCallback callback) noexcept {                 \
        detail::gFovWithoutGameplayOverride.store(callback, std::memory_order_release);                                \
    }                                                                                                                  \
    void setViewRenderObjectCallbacks(ViewRenderObjectCallbacks callbacks) noexcept {                                  \
        detail::gViewRenderObjectBefore.store(callbacks.beforeCreate, std::memory_order_release);                      \
        detail::gViewRenderObjectAfter.store(callbacks.afterCreate, std::memory_order_release);                        \
    }

#define PLAYBACK_DEFINE_CLIENT_UPDATE_1ARG_HOOK()                                                                      \
    namespace {                                                                                                        \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        PlaybackClientUpdateHook,                                                                                      \
        ll::memory::HookPriority::Normal,                                                                              \
        ClientInstance,                                                                                                \
        &ClientInstance::$update,                                                                                      \
        bool,                                                                                                          \
        bool isInitFinished                                                                                            \
    ) {                                                                                                                \
        auto const callbacks = detail::loadClientUpdateCallbacks();                                                    \
        if (callbacks.beforeUpdate) callbacks.beforeUpdate();                                                          \
        auto const result = origin(isInitFinished);                                                                    \
        if (callbacks.afterUpdate) callbacks.afterUpdate(*this, isInitFinished);                                       \
        return result;                                                                                                 \
    }                                                                                                                  \
    }                                                                                                                  \
    bool hookClientUpdate(bool enable) {                                                                               \
        return enable ? PlaybackClientUpdateHook::hook() == 0 : PlaybackClientUpdateHook::unhook();                    \
    }

#define PLAYBACK_DEFINE_CLIENT_UPDATE_2ARG_HOOK()                                                                      \
    namespace {                                                                                                        \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        PlaybackClientUpdateHook,                                                                                      \
        ll::memory::HookPriority::Normal,                                                                              \
        ClientInstance,                                                                                                \
        &ClientInstance::$update,                                                                                      \
        bool,                                                                                                          \
        bool isInitFinished,                                                                                           \
        bool allowGameUpdate                                                                                           \
    ) {                                                                                                                \
        auto const callbacks = detail::loadClientUpdateCallbacks();                                                    \
        if (callbacks.beforeUpdate) callbacks.beforeUpdate();                                                          \
        auto const result = origin(isInitFinished, allowGameUpdate);                                                   \
        if (callbacks.afterUpdate) callbacks.afterUpdate(*this, isInitFinished);                                       \
        return result;                                                                                                 \
    }                                                                                                                  \
    }                                                                                                                  \
    bool hookClientUpdate(bool enable) {                                                                               \
        return enable ? PlaybackClientUpdateHook::hook() == 0 : PlaybackClientUpdateHook::unhook();                    \
    }

#define PLAYBACK_DEFINE_TIMER_ADVANCE_TIME_NOOP_HOOK()                                                                 \
    bool hasTimerAdvanceTimeHook() noexcept { return false; }                                                          \
    bool hookTimerAdvanceTime(bool) { return true; }

#define PLAYBACK_DEFINE_TIMER_ADVANCE_TIME_2ARG_HOOK()                                                                 \
    namespace {                                                                                                        \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        OfflineReplayTickGrantHook,                                                                                    \
        ll::memory::HookPriority::Normal,                                                                              \
        Timer,                                                                                                         \
        &Timer::advanceTime,                                                                                           \
        void,                                                                                                          \
        float preferredFrameStep,                                                                                      \
        bool  forceOnlySingleTick                                                                                      \
    ) {                                                                                                                \
        origin(preferredFrameStep, forceOnlySingleTick);                                                               \
        detail::runTimerAfterAdvanceTime(*this);                                                                       \
    }                                                                                                                  \
    }                                                                                                                  \
    bool hasTimerAdvanceTimeHook() noexcept { return true; }                                                           \
    bool hookTimerAdvanceTime(bool enable) {                                                                           \
        return enable ? OfflineReplayTickGrantHook::hook() == 0 : OfflineReplayTickGrantHook::unhook();                \
    }

#define PLAYBACK_DEFINE_ACTOR_RENDER_POS_ROT_NOOP_HOOK()                                                               \
    bool hookActorRenderPosRot(bool) { return true; }

#define PLAYBACK_DEFINE_ACTOR_RENDER_POS_ROT_HOOK()                                                                    \
    namespace {                                                                                                        \
    using ActorRenderPosRotFn =                                                                                        \
        void (ActorRenderDispatcher::*)(BaseActorRenderContext&, Actor&, Vec3 const&, Vec2 const&, bool);              \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        SubjectHideRenderPosRotHook,                                                                                   \
        ll::memory::HookPriority::Lowest,                                                                              \
        ActorRenderDispatcher,                                                                                         \
        static_cast<ActorRenderPosRotFn>(&ActorRenderDispatcher::render),                                              \
        void,                                                                                                          \
        BaseActorRenderContext& context,                                                                               \
        Actor&                  entity,                                                                                \
        Vec3 const&             pos,                                                                                   \
        Vec2 const&             rot,                                                                                   \
        bool                    ignoreLighting                                                                         \
    ) {                                                                                                                \
        if (detail::shouldHideActorRenderPosRot(entity)) return;                                                       \
        origin(context, entity, pos, rot, ignoreLighting);                                                             \
    }                                                                                                                  \
    }                                                                                                                  \
    bool hookActorRenderPosRot(bool enable) {                                                                          \
        return enable ? SubjectHideRenderPosRotHook::hook() == 0 : SubjectHideRenderPosRotHook::unhook();              \
    }

#define PLAYBACK_DEFINE_FOV_WITHOUT_GAMEPLAY_LEVEL_RENDERER_HOOK()                                                     \
    namespace {                                                                                                        \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        ReplayCameraFovWithoutGameplayHook,                                                                            \
        ll::memory::HookPriority::Lowest,                                                                              \
        LevelRendererPlayer,                                                                                           \
        &LevelRendererPlayer::getFovWithoutGameplay,                                                                   \
        float                                                                                                          \
    ) {                                                                                                                \
        float const native = origin();                                                                                 \
        if (auto const overrideFov = detail::resolveFovWithoutGameplayDegrees()) return *overrideFov;                  \
        return native;                                                                                                 \
    }                                                                                                                  \
    }                                                                                                                  \
    bool hookFovWithoutGameplay(bool enable) {                                                                         \
        return enable ? ReplayCameraFovWithoutGameplayHook::hook() == 0                                                \
                      : ReplayCameraFovWithoutGameplayHook::unhook();                                                  \
    }

#define PLAYBACK_DEFINE_FOV_WITHOUT_GAMEPLAY_CAMERA_API_HOOK()                                                         \
    namespace {                                                                                                        \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        ReplayCameraFovWithoutGameplayHook,                                                                            \
        ll::memory::HookPriority::Lowest,                                                                              \
        ::CameraAPI,                                                                                                   \
        &::CameraAPI::$tryGetFOV,                                                                                      \
        ::std::optional<float>                                                                                         \
    ) {                                                                                                                \
        auto const native = origin();                                                                                  \
        if (!native) return native;                                                                                    \
        if (auto const overrideFov = detail::resolveFovWithoutGameplayRadians()) return overrideFov;                   \
        return native;                                                                                                 \
    }                                                                                                                  \
    }                                                                                                                  \
    bool hookFovWithoutGameplay(bool enable) {                                                                         \
        return enable ? ReplayCameraFovWithoutGameplayHook::hook() == 0                                                \
                      : ReplayCameraFovWithoutGameplayHook::unhook();                                                  \
    }

#define PLAYBACK_DEFINE_VIEW_RENDER_OBJECT_MOVE_HOOK()                                                                 \
    namespace {                                                                                                        \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        ReplayCameraViewRenderObjectHook,                                                                              \
        ll::memory::HookPriority::Lowest,                                                                              \
        LevelRendererPlayer,                                                                                           \
        &LevelRendererPlayer::createViewRenderObject,                                                                  \
        ::ViewRenderObject,                                                                                            \
        ::ScreenContext& screenContext,                                                                                \
        ::SubClientId    clientSubId                                                                                   \
    ) {                                                                                                                \
        auto const callbacks = detail::loadViewRenderObjectCallbacks();                                                \
        if (callbacks.beforeCreate) callbacks.beforeCreate(*this);                                                     \
        auto result = origin(screenContext, clientSubId);                                                              \
        if (callbacks.afterCreate) callbacks.afterCreate(*this, &result);                                              \
        return result;                                                                                                 \
    }                                                                                                                  \
    }                                                                                                                  \
    bool hookViewRenderObject(bool enable) {                                                                           \
        return enable ? ReplayCameraViewRenderObjectHook::hook() == 0 : ReplayCameraViewRenderObjectHook::unhook();    \
    }

#define PLAYBACK_DEFINE_VIEW_RENDER_OBJECT_RETURN_SLOT_HOOK()                                                          \
    namespace {                                                                                                        \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        ReplayCameraViewRenderObjectHook,                                                                              \
        ll::memory::HookPriority::Lowest,                                                                              \
        LevelRendererPlayer,                                                                                           \
        ll::memory::unchecked(&LevelRendererPlayer::createViewRenderObject),                                           \
        ::ViewRenderObject*,                                                                                           \
        ::ViewRenderObject* renderObject,                                                                              \
        ::ScreenContext&    screenContext,                                                                             \
        ::SubClientId       clientSubId                                                                                \
    ) {                                                                                                                \
        auto const callbacks = detail::loadViewRenderObjectCallbacks();                                                \
        if (callbacks.beforeCreate) callbacks.beforeCreate(*this);                                                     \
        auto* result = origin(renderObject, screenContext, clientSubId);                                               \
        if (callbacks.afterCreate) callbacks.afterCreate(*this, result);                                               \
        return result;                                                                                                 \
    }                                                                                                                  \
    }                                                                                                                  \
    bool hookViewRenderObject(bool enable) {                                                                           \
        return enable ? ReplayCameraViewRenderObjectHook::hook() == 0 : ReplayCameraViewRenderObjectHook::unhook();    \
    }

} // namespace playback::game::variants
