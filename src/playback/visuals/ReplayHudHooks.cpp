#include "ReplayHudHooks.h"

#include "ReplayEntityInterpolator.h"
#include "ReplayHudVisibility.h"
#include "playback/generated/SdkExports.h"
#include "playback/ports/PlatformHost.h"
#include "playback/replay/ReplaySession.h"
#include "playback/runtime/VtablePatch.h"

#include "ll/api/event/EventBus.h"
#include "ll/api/event/ListenerBase.h"
#include "ll/api/event/render/UIRenderEvent.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/service/Bedrock.h"
#if PLAYBACK_SDK_HAS_MC_OPTION_REGISTRY_FULL
#include "mc/client/options/IOptionRegistry.h"
using HideHudOptionsT = IOptionRegistry;
#elif __has_include("mc/client/options/IOptionRegistry.h")
#include "mc-external/IOptionRegistry.h"
using HideHudOptionsT = IOptionRegistry;
#else
#include "mc/client/options/IOptions.h"
using HideHudOptionsT = IOptions;
#endif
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
#include <shared_mutex>
#include <unordered_map>

namespace playback::visuals {

namespace {

constexpr int UnknownGameType = -1;

std::atomic<int>       gGameType{UnknownGameType};
bool                   gInstalled = false;
bool                   gTickOk{};
bool                   gSurvivalUiOk{};
bool                   gSpectatorOk{};
ll::event::ListenerPtr gAfterUiHighest;
ll::event::ListenerPtr gAfterUiLowest;
thread_local bool      gInModHudRender = false;

using GetHideHudFn = bool (*)(HideHudOptionsT const*);

struct HideHudHookState {
    std::shared_mutex                        mutex;
    std::unordered_map<void**, GetHideHudFn> originals;
};

HideHudHookState& hideHudHookState() {
    static HideHudHookState state;
    return state;
}

std::optional<size_t> hideHudSlot() {
    static std::optional<size_t> const slot = []() -> std::optional<size_t> {
        auto const index = runtime::resolveVtableIndex(&HideHudOptionsT::getHideHud);
        if (!index) {
            ports::logWarn("Unable to resolve getHideHud vtable slot; mod HUD hide-HUD sync disabled");
            return std::nullopt;
        }
        return index;
    }();
    return slot;
}

bool getHideHudDetour(HideHudOptionsT const* self) {
    GetHideHudFn original = nullptr;
    {
        auto&            state = hideHudHookState();
        std::shared_lock lock(state.mutex);
        auto const       it = state.originals.find(*reinterpret_cast<void** const*>(self));
        if (it != state.originals.end()) original = it->second;
    }
    bool const hidden = original ? original(self) : false;
    if (!gInModHudRender) return hidden;
    return hidden || !shouldShowFirstPersonModHud();
}

void wrapHideHud(HideHudOptionsT const& options) {
    auto const slotIndex = hideHudSlot();
    if (!slotIndex) return;
    auto** const vtable = *reinterpret_cast<void** const*>(&options);
    auto* const  detour = reinterpret_cast<void*>(&getHideHudDetour);
    if (std::atomic_ref(vtable[*slotIndex]).load(std::memory_order_acquire) == detour) return;
    auto&            state = hideHudHookState();
    std::unique_lock lock(state.mutex);
    if (vtable[*slotIndex] == detour) return;
    state.originals[vtable] = reinterpret_cast<GetHideHudFn>(vtable[*slotIndex]);
    runtime::setVtableSlot(vtable, *slotIndex, detour);
}

void unwrapHideHud() {
    auto&            state = hideHudHookState();
    std::unique_lock lock(state.mutex);
    if (state.originals.empty()) return;
    auto const slotIndex = hideHudSlot();
    if (!slotIndex) return;
    for (auto const& [vtable, original] : state.originals) {
        if (vtable[*slotIndex] == reinterpret_cast<void*>(&getHideHudDetour)) {
            runtime::setVtableSlot(vtable, *slotIndex, reinterpret_cast<void*>(original));
        }
    }
}

// While a replay subject is on screen. Another player's unknown or spectator mode still shows the survival HUD,
// because the observer itself is a spectator and would otherwise hide the hotbar.
std::optional<GameType> drivenGameType() {
    // A followed mob has no hotbar or hearts to show; the spectator observer's own HUD stays.
    if (!isReplaySubjectViewDriven() || !isReplaySubjectPlayer()) return std::nullopt;
    if (isHudElementHiddenNow(HudElement::Hotbar)) return GameType::Spectator;
    int const value = gGameType.load(std::memory_order_acquire);
    if (!isReplaySubjectRecorder()) {
        if (value == UnknownGameType) return GameType::Survival;
        auto const mode = static_cast<GameType>(value);
        if (mode == GameType::Spectator || mode == GameType::Default || mode == GameType::Undefined) {
            return GameType::Survival;
        }
        return mode;
    }
    if (value == UnknownGameType) return std::nullopt;
    return static_cast<GameType>(value);
}

// The tick copies the screen model's creative / spectator answers into mIsCreative / mIsSpectator; those flags drive
// the HUD bindings. Overwrite them after the copy. When the replay stops, the next tick sees the observer's answer
// differ from the value left here and rewrites and dirties it itself.
LL_TYPE_INSTANCE_HOOK(
    HudTickHook,
    ll::memory::HookPriority::High,
    HudScreenController,
    &HudScreenController::$tick,
    ui::DirtyFlag
) {
    auto       flags = origin();
    auto const mode  = drivenGameType();
    if (!mode) return flags;
    bool const creative  = *mode == GameType::Creative;
    bool const spectator = *mode == GameType::Spectator;
    if (mIsCreative != creative || mIsSpectator != spectator) {
        mIsCreative  = creative;
        mIsSpectator = spectator;
        flags = static_cast<ui::DirtyFlag>(static_cast<uint>(flags) | static_cast<uint>(ui::DirtyFlag::UpdateBinds));
    }
    return flags;
}

// Vanilla asks the local player directly, so the tick hook above cannot reach this answer.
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
    if (this == static_cast<Actor*>(replay::ReplaySession::getInstance().getReplayPlayer())) {
        return !shouldShowFirstPersonModHud();
    }
    return origin();
}

} // namespace

void installReplayHudHooks() {
    if (gInstalled) return;
    gInstalled    = true;
    gTickOk       = HudTickHook::hook() == 0;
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
            if (auto client = ll::service::getClientInstance()) {
                wrapHideHud(client->getOptions());
            }
        },
        ll::event::EventPriority::Highest
    );
    gAfterUiLowest = bus.emplaceListener<ll::event::AfterUIRenderEvent>(
        [](ll::event::AfterUIRenderEvent&) { gInModHudRender = false; },
        ll::event::EventPriority::Lowest
    );

    if (gTickOk && gSurvivalUiOk && gSpectatorOk && gAfterUiHighest && gAfterUiLowest) {
        ports::logDebug("Replay HUD hooks installed");
    } else {
        ports::logWarn(
            "Replay HUD hooks incomplete: tick={} showSurvivalUi={} isSpectator={} afterUi=({}, {})",
            gTickOk,
            gSurvivalUiOk,
            gSpectatorOk,
            static_cast<bool>(gAfterUiHighest),
            static_cast<bool>(gAfterUiLowest)
        );
    }
}

void releaseReplayHudHooks() {
    gGameType.store(UnknownGameType, std::memory_order_release);
    if (!gInstalled) return;
    auto& bus = ll::event::EventBus::getInstance();
    if (gAfterUiHighest) {
        bus.removeListener(gAfterUiHighest);
        gAfterUiHighest.reset();
    }
    if (gAfterUiLowest) {
        bus.removeListener(gAfterUiLowest);
        gAfterUiLowest.reset();
    }
    gInModHudRender = false;
    unwrapHideHud();
    if (gSpectatorOk) ActorIsSpectatorHook::unhook();
    if (gTickOk) HudTickHook::unhook();
    if (gSurvivalUiOk) HudShowSurvivalUiHook::unhook();
    gTickOk = gSurvivalUiOk = gSpectatorOk = false;
    gInstalled                             = false;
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
