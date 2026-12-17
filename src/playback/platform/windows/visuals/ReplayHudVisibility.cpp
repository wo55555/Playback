#include "playback/visuals/ReplayHudVisibility.h"

#include "playback/exporting/ExportActivity.h"
#include "playback/platform/windows/Playback.h"
#include "playback/platform/windows/hooks/WindowsHookTeardown.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"
#include "playback/platform/windows/screen/MainMenuHooks.h"
#include "playback/ports/PlatformHost.h"
#include "playback/visuals/ReplayHudHooks.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/gui/DirtyFlag.h"
#include "mc/client/gui/Font.h"
#include "mc/client/gui/screens/controllers/HudScreenController.h"
#include "mc/client/renderer/Tessellator.h"
#include "mc/client/renderer/actor/ActorRenderDispatcher.h"
#include "mc/deps/core/math/Color.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/core/string/StringHash.h"
#include "mc/deps/minecraft_renderer/objects/NameTagRenderObject.h"
#include "mc/world/actor/Actor.h"

#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace playback::visuals {

namespace {

constexpr uint32_t WholeHudBit = 1u << HudElementCount;
constexpr uint32_t UnknownMask = ~0u;

constexpr HudElement kHudScreenElements[] = {
    HudElement::Chat,
    HudElement::BossBar,
    HudElement::Title,
    HudElement::Scoreboard,
    HudElement::ActionBar,
    HudElement::Hotbar,
};

screen::detail::ScreenCallbackGate gHudVisibilityCallbacks;
std::atomic<uint32_t>              gLastHiddenMask{UnknownMask};

[[nodiscard]] uint32_t hudScreenHiddenMaskNow() {
    uint32_t mask = 0;
    for (auto elem : kHudScreenElements) {
        if (isHudElementHiddenNow(elem)) mask |= 1u << static_cast<uint32_t>(elem);
    }
    if (isWholeHudHiddenNow()) mask |= WholeHudBit;
    return mask;
}

// The editor, its preview and the export all run inside the replay session.
bool pcReplayHudContextActive() noexcept {
    auto* session = replay::tryActiveReplaySession();
    return Playback::getInstance().isReplayMode() || (session && session->isActive())
        || exporting::isExportActivityActive();
}

struct ReplayHudContextProbeRegistrar {
    ReplayHudContextProbeRegistrar() noexcept { setReplayHudContextProbe(&pcReplayHudContextActive); }
};

ReplayHudContextProbeRegistrar const gReplayHudContextProbeRegistrar{};

// The pack negates these, so a binding that never got registered leaves the vanilla HUD untouched.
void registerBindings(HudScreenController& ctrl) {
    auto const bind = [&ctrl](StringHash const& name, auto getter) {
        ctrl.bindBool(name, gHudVisibilityCallbacks.wrap(getter), gHudVisibilityCallbacks.wrap([] { return true; }));
    };
    bind(StringHash("#playback_hud_hidden"), [] { return isWholeHudHiddenNow(); });
    bind(StringHash("#playback_hud_chat_hidden"), [] { return isHudElementHiddenNow(HudElement::Chat); });
    bind(StringHash("#playback_hud_boss_bar_hidden"), [] { return isHudElementHiddenNow(HudElement::BossBar); });
    bind(StringHash("#playback_hud_title_hidden"), [] { return isHudElementHiddenNow(HudElement::Title); });
    bind(StringHash("#playback_hud_scoreboard_hidden"), [] { return isHudElementHiddenNow(HudElement::Scoreboard); });
    bind(StringHash("#playback_hud_action_bar_hidden"), [] { return isHudElementHiddenNow(HudElement::ActionBar); });
}

LL_TYPE_INSTANCE_HOOK(
    HudVisibilityBindHook,
    ll::memory::HookPriority::Normal,
    HudScreenController,
    &HudScreenController::$ctor,
    void*,
    std::shared_ptr<ClientInstanceScreenModel> model
) {
    screen::detail::ScreenCallbackGate::Lease registration(gHudVisibilityCallbacks);
    auto* result = origin(std::move(model));
    if (registration) {
        registerBindings(*this);
        gLastHiddenMask.store(UnknownMask, std::memory_order_relaxed);
    }
    return result;
}

// Single HudScreenTick hook shared with ReplayHudHooks: copies driven game-mode flags and dirties HUD visibility.
LL_TYPE_INSTANCE_HOOK(
    HudVisibilityTickHook,
    ll::memory::HookPriority::High,
    HudScreenController,
    &HudScreenController::$tick,
    ::ui::DirtyFlag
) {
    screen::detail::ScreenCallbackGate::Lease call(gHudVisibilityCallbacks);
    if (!call) return origin();
    auto result = origin();
    if (!call) return result;
    bool dirty  = syncReplayHudGameType(*this);
    // HUD bindings only re-evaluate on a dirty tick; ignore 3D name tag bits here.
    auto const mask = hudScreenHiddenMaskNow();
    if (gLastHiddenMask.exchange(mask, std::memory_order_relaxed) != mask) dirty = true;
    if (dirty) {
        result =
            static_cast<::ui::DirtyFlag>(static_cast<uint>(result) | static_cast<uint>(::ui::DirtyFlag::UpdateBinds));
    }
    return result;
}

LL_TYPE_INSTANCE_HOOK(
    NameTagVisibilityHook,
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
    screen::detail::ScreenCallbackGate::Lease call(gHudVisibilityCallbacks);
    if (call && isNameTagHiddenNow(actor.isPlayer())) return {};
    return origin(font, tessellator, actor, str, camTargetPos, a, color);
}

bool bindHooked    = false;
bool tickHooked    = false;
bool nameTagHooked = false;

bool removeHudVisibilityHooks() {
    gHudVisibilityCallbacks.close();
    if (nameTagHooked) nameTagHooked = !NameTagVisibilityHook::unhook();
    if (tickHooked) tickHooked = !HudVisibilityTickHook::unhook();
    if (bindHooked) bindHooked = !HudVisibilityBindHook::unhook();
    if (nameTagHooked || tickHooked || bindHooked || !gHudVisibilityCallbacks.idle()) return false;
    setHudHiddenForExport(false);
    gLastHiddenMask.store(UnknownMask, std::memory_order_relaxed);
    return true;
}

} // namespace

void hookReplayHudVisibility(bool enable) {
    if (enable) {
        if (!gHudVisibilityCallbacks.active() && !gHudVisibilityCallbacks.idle()) {
            ports::logError("Cannot reactivate replay HUD visibility while previous callbacks are outstanding");
            return;
        }
        if (!bindHooked) bindHooked = HudVisibilityBindHook::hook() == 0;
        if (!tickHooked) tickHooked = HudVisibilityTickHook::hook() == 0;
        if (!nameTagHooked) nameTagHooked = NameTagVisibilityHook::hook() == 0;
        gHudVisibilityCallbacks.open();
        if (!bindHooked || !tickHooked) {
            ports::logWarn("Replay HUD element toggles are unavailable");
        }
        if (!nameTagHooked) {
            ports::logWarn("Replay name tag visibility toggles are unavailable");
        }
    } else if (!platform::windows::tryUnhookReplayHudVisibility()) {
        ports::logWarn("Failed to remove replay HUD visibility hooks");
    }
}

} // namespace playback::visuals

namespace playback::platform::windows {
bool tryUnhookReplayHudVisibility() { return visuals::removeHudVisibilityHooks(); }
} // namespace playback::platform::windows
