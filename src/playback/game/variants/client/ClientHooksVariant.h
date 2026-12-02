#pragma once

#include <optional>

class Actor;
class ClientInstance;
class LevelRendererPlayer;
class Timer;
struct ViewRenderObject;

namespace playback::game::variants {

// ClientInstance::$update (1-arg on 26.10..26.50, 2-arg on 26.60+).
struct ClientUpdateCallbacks {
    void (*beforeUpdate)(){};
    void (*afterUpdate)(::ClientInstance& client, bool isInitFinished){};
};

void setClientUpdateCallbacks(ClientUpdateCallbacks callbacks) noexcept;
[[nodiscard]] bool hookClientUpdate(bool enable);

// Timer::advanceTime (2-arg on 26.60+, no-op on 26.10..26.50).
using TimerAfterAdvanceTimeCallback = void (*)(::Timer& timer);

void setTimerAfterAdvanceTimeCallback(TimerAfterAdvanceTimeCallback callback) noexcept;
[[nodiscard]] bool hasTimerAdvanceTimeHook() noexcept;
[[nodiscard]] bool hookTimerAdvanceTime(bool enable);

// ActorRenderDispatcher::render pos/rot overload (26.20 only, no-op elsewhere).
using ActorRenderShouldHideCallback = bool (*)(::Actor& entity);

void setActorRenderPosRotHideCallback(ActorRenderShouldHideCallback callback) noexcept;
[[nodiscard]] bool hookActorRenderPosRot(bool enable);

// Non-gameplay FOV hook (LevelRendererPlayer::getFovWithoutGameplay on 26.10..26.20,
// CameraAPI::$tryGetFOV on 26.40+). Callback returns override FOV in degrees.
using FovWithoutGameplayOverrideCallback = std::optional<float> (*)();

void setFovWithoutGameplayOverrideCallback(FovWithoutGameplayOverrideCallback callback) noexcept;
[[nodiscard]] bool hookFovWithoutGameplay(bool enable);

// LevelRendererPlayer::createViewRenderObject (by-value move on 26.10..26.50,
// caller return-slot pointer on 26.60+).
struct ViewRenderObjectCallbacks {
    void (*beforeCreate)(::LevelRendererPlayer& level){};
    void (*afterCreate)(::LevelRendererPlayer& level, ::ViewRenderObject* viewRenderObject){};
};

void setViewRenderObjectCallbacks(ViewRenderObjectCallbacks callbacks) noexcept;
[[nodiscard]] bool hookViewRenderObject(bool enable);

} // namespace playback::game::variants
