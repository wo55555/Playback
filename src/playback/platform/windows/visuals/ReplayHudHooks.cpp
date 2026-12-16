#include "playback/visuals/ReplayHudHooks.h"

#include "playback/game/compat/OptionsCompat.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/hooks/WindowsHookTeardown.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"
#include "playback/ports/PlatformHost.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include "ll/api/event/EventBus.h"
#include "ll/api/event/ListenerBase.h"
#include "ll/api/event/render/UIRenderEvent.h"
#include "ll/api/memory/Hook.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/gui/DirtyFlag.h"
#include "mc/client/gui/controls/VisualTree.h"
#include "mc/client/gui/screens/ScreenView.h"
#include "mc/client/gui/screens/controllers/HudScreenController.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/GameType.h"

#include <atomic>
#include <mutex>
#include <optional>
#include <type_traits>

namespace playback::visuals {

namespace {

constexpr int UnknownGameType = -1;

std::atomic<int>       gGameType{UnknownGameType};
std::atomic_bool       gInstalled{false};
bool                   gSurvivalUiOk{};
bool                   gSpectatorOk{};
ll::event::ListenerPtr gAfterUiHighest;
ll::event::ListenerPtr gAfterUiLowest;
thread_local bool      gInModHudRender = false;

std::mutex& lifecycleMutex() {
    static std::mutex mutex;
    return mutex;
}

bool shouldForceHideHudForModRender() { return gInModHudRender && !shouldShowFirstPersonModHud(); }

// While a replay subject is on screen. Another player's unknown or spectator mode still shows the survival HUD,
// because the observer itself is a spectator and would otherwise hide the hotbar.
std::optional<GameType> drivenGameType() {
    // A followed mob or third-person view has no hotbar or hearts to show; the spectator observer's own HUD stays.
    if (!isReplaySubjectViewDriven() || !isReplaySubjectPlayer() || isReplaySubjectThirdPerson()) {
        return std::nullopt;
    }
    // With the hotbar switched off the observer's own spectator HUD is what remains, and it has none.
    auto const mode = drivenReplayHudGameType(
        isHudElementHiddenNow(HudElement::Hotbar),
        gGameType.load(std::memory_order_acquire),
        isReplaySubjectRecorder()
    );
    if (!mode) return std::nullopt;
    return static_cast<GameType>(*mode);
}

// Vanilla asks the local player directly, so the screen model hooks above cannot reach this answer.
LL_TYPE_INSTANCE_HOOK(
    HudShowSurvivalUiHook,
    ll::memory::HookPriority::High,
    HudScreenController,
    &HudScreenController::_showSurvivalUI,
    bool
) {
    bool const value = origin();
    auto const mode  = drivenGameType();
    if (!mode) return value;
    return *mode != GameType::Creative && *mode != GameType::Spectator;
}

// Mods drawing HUD overlays on AfterUIRenderEvent query the observer's isSpectator(); mirror the 1P subject state.
LL_TYPE_INSTANCE_HOOK(ActorIsSpectatorHook, ll::memory::HookPriority::Normal, Actor, &Actor::isSpectator, bool) {
    if (!gInModHudRender) return origin();
    auto* bridge = replay::tryActiveReplayHookBridge();
    if (bridge && this == static_cast<Actor*>(bridge->getReplayPlayer())) {
        return !shouldShowFirstPersonModHud();
    }
    return origin();
}

} // namespace

void installReplayHudHooks() {
    std::lock_guard lock(lifecycleMutex());
    if (gInstalled.load(std::memory_order_acquire)) return;
    gSurvivalUiOk = HudShowSurvivalUiHook::hook() == 0;
    gSpectatorOk  = ActorIsSpectatorHook::hook() == 0;

    auto& bus       = ll::event::EventBus::getInstance();
    gAfterUiHighest = bus.emplaceListener<ll::event::AfterUIRenderEvent>(
        [](ll::event::AfterUIRenderEvent& event) {
            gInModHudRender = false;
            if (!isReplayHudContextActive()) return;
            auto const& tree = event.screenView().mVisualTree;
            if (!tree || !tree->mRootControlName->ends_with(".hud_screen")) return;
            gInModHudRender = true;
            if (auto client = playback::game::clientInstance()) {
                playback::game::compat::wrapOptionsHideHud(*client, &shouldForceHideHudForModRender);
            }
        },
        ll::event::EventPriority::Highest
    );
    gAfterUiLowest = bus.emplaceListener<ll::event::AfterUIRenderEvent>(
        [](ll::event::AfterUIRenderEvent&) { gInModHudRender = false; },
        ll::event::EventPriority::Lowest
    );
    gInstalled.store(true, std::memory_order_release);

    if (gSurvivalUiOk && gSpectatorOk && gAfterUiHighest && gAfterUiLowest) {
        ports::logDebug("Replay HUD hooks installed");
    } else {
        ports::logWarn(
            "Replay HUD hooks incomplete: showSurvivalUi={} isSpectator={} afterUi=({}, {})",
            gSurvivalUiOk,
            gSpectatorOk,
            static_cast<bool>(gAfterUiHighest),
            static_cast<bool>(gAfterUiLowest)
        );
    }
}

static bool tryReleaseReplayHudHooks() {
    std::lock_guard lock(lifecycleMutex());
    gGameType.store(UnknownGameType, std::memory_order_release);
    if (!gInstalled.load(std::memory_order_acquire)) return true;
    auto&      bus            = ll::event::EventBus::getInstance();
    auto const removeListener = [&bus](auto& listener) {
        if (!listener) return;
        if constexpr (std::is_void_v<decltype(bus.removeListener(listener))>) {
            bus.removeListener(listener);
        } else if (!bus.removeListener(listener)) {
            return;
        }
        listener.reset();
    };
    removeListener(gAfterUiHighest);
    removeListener(gAfterUiLowest);
    gInModHudRender = false;
    playback::game::compat::unwrapOptionsHideHud();
    if (gSpectatorOk && ActorIsSpectatorHook::unhook()) gSpectatorOk = false;
    if (gSurvivalUiOk && HudShowSurvivalUiHook::unhook()) gSurvivalUiOk = false;
    if (gAfterUiHighest || gAfterUiLowest || gSpectatorOk || gSurvivalUiOk) return false;
    gInstalled.store(false, std::memory_order_release);
    return true;
}

void releaseReplayHudHooks() {
    if (!platform::windows::tryUnhookReplayHud()) ports::logError("Unable to remove all replay HUD hooks");
}

bool syncReplayHudGameType(HudScreenController& controller) {
    if (!gInstalled.load(std::memory_order_acquire)) return false;
    auto const mode = drivenGameType();
    if (!mode) return false;
    bool const creative  = *mode == GameType::Creative;
    bool const spectator = *mode == GameType::Spectator;
    if (controller.mIsCreative != creative || controller.mIsSpectator != spectator) {
        controller.mIsCreative  = creative;
        controller.mIsSpectator = spectator;
        return true;
    }
    return false;
}

void setReplayHudGameType(int gameType) { gGameType.store(gameType, std::memory_order_release); }

bool shouldShowFirstPersonModHud() {
    if (!isReplayHudContextActive() || isWholeHudHiddenNow() || isHudElementHiddenNow(HudElement::Hotbar)) {
        return false;
    }
    if (!isReplaySubjectViewDriven() || !isReplaySubjectPlayer() || isReplaySubjectThirdPerson()) {
        return false;
    }
    auto const mode = drivenGameType();
    return mode.has_value() && *mode != GameType::Spectator;
}

} // namespace playback::visuals

bool playback::platform::windows::tryUnhookReplayHud() { return visuals::tryReleaseReplayHudHooks(); }
