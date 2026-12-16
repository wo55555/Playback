#include "playback/platform/windows/screen/MainMenuHooks.h"

#include "playback/editor/ReplayUI.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"
#include "playback/ports/PlatformHost.h"
#include "playback/profiles/ActiveProfile.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/gui/ViewRequest.h"
#include "mc/client/gui/controls/UIPropertyBag.h"
#include "mc/client/gui/screens/ScreenView.h"
#include "mc/client/gui/screens/controllers/MainMenuScreenController.h"
#include "mc/client/gui/screens/controllers/MinecraftScreenController.h"
#include "mc/client/gui/screens/controllers/StartMenuScreenController.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>

namespace playback::screen {

namespace {

std::unordered_set<MinecraftScreenController*> gEventControllers;

constexpr std::string_view kButtonOpenReplays      = "button.playback_open_replays";
constexpr auto             kConsumeAndRefreshFocus = static_cast<::ui::ViewRequest>(
    static_cast<uint>(::ui::ViewRequest::ConsumeEvent) | static_cast<uint>(::ui::ViewRequest::DelayedFocusRefresh)
);

void ensureEvents(MinecraftScreenController& ctrl) {
    if (!gEventControllers.insert(&ctrl).second) return;
    ctrl.registerButtonPressedHandler(ctrl._getNameId(std::string(kButtonOpenReplays)), [](UIPropertyBag*) {
        editor::submitEditorAction({state::EditorActionType::OpenReplayBrowser});
        return kConsumeAndRefreshFocus;
    });
}

template <typename T>
concept HasStartMenuRegisterEventHandlers = requires(T& c) { c._registerEventHandlers(); };

template <typename T>
concept HasStartMenuOnCreation = requires(T& c) { c.$onCreation(); };

template <typename T = ::StartMenuScreenController>
struct StartMenuRegisterEventsHook
: game::MemberHookBase<StartMenuRegisterEventsHook<T>, T, ll::memory::HookPriority::Normal, void()> {
    using Base = game::MemberHookBase<StartMenuRegisterEventsHook<T>, T, ll::memory::HookPriority::Normal, void()>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::_registerEventHandlers; }

    void detour() {
        this->origin();
        ensureEvents(*this);
    }
};

// 26.40+ inlined _registerEventHandlers into StartMenuScreenController's constructor; hook $onCreation instead.
template <typename T = ::StartMenuScreenController>
struct StartMenuOnCreationHook
: game::MemberHookBase<StartMenuOnCreationHook<T>, T, ll::memory::HookPriority::Normal, void()> {
    using Base = game::MemberHookBase<StartMenuOnCreationHook<T>, T, ll::memory::HookPriority::Normal, void()>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::$onCreation; }

    void detour() {
        this->origin();
        ensureEvents(*this);
    }
};

template <typename T = ::StartMenuScreenController>
bool installStartMenuEventsHook() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        return true;
    } else if constexpr (HasStartMenuRegisterEventHandlers<T>) {
        return StartMenuRegisterEventsHook<T>::hook() == 0;
    } else if constexpr (HasStartMenuOnCreation<T>) {
        return StartMenuOnCreationHook<T>::hook() == 0;
    } else {
        return true;
    }
}

template <typename T = ::StartMenuScreenController>
bool uninstallStartMenuEventsHook() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        return true;
    } else if constexpr (HasStartMenuRegisterEventHandlers<T>) {
        return StartMenuRegisterEventsHook<T>::unhook();
    } else if constexpr (HasStartMenuOnCreation<T>) {
        return StartMenuOnCreationHook<T>::unhook();
    } else {
        return true;
    }
}

} // namespace

LL_TYPE_INSTANCE_HOOK(
    MainMenuOpenHook,
    ll::memory::HookPriority::Normal,
    MainMenuScreenController,
    &MainMenuScreenController::$onOpen,
    void
) {
    origin();
    ensureEvents(*this);
}

LL_TYPE_INSTANCE_HOOK(
    StartMenuTickHook,
    ll::memory::HookPriority::Normal,
    StartMenuScreenController,
    &StartMenuScreenController::$tick,
    ::ui::DirtyFlag
) {
    if (auto* bridge = replay::tryActiveReplayHookBridge()) {
        bridge->setMinecraftScreenModel(mMinecraftScreenModel);
    }
    setSuspendInput(editor::isReplayBrowserVisible());
    return origin();
}

LL_TYPE_INSTANCE_HOOK(
    ScreenViewPointerLocationHook,
    ll::memory::HookPriority::High,
    ScreenView,
    &ScreenView::_handlePointerLocation,
    void,
    ::glm::vec2 const& position,
    ::FocusImpact      focusImpact,
    bool               forceHandleWhenMotionless,
    bool               isRightStickScrolling
) {
    if (editor::isReplayBrowserVisible()) return;
    origin(position, focusImpact, forceHandleWhenMotionless, isRightStickScrolling);
}

namespace {

struct MenuHookSlot {
    char const* name;
    bool (*hook)();
    bool (*unhook)();
    bool installed{};
};

template <class H>
MenuHookSlot makeMenuSlot(char const* name) {
    return MenuHookSlot{name, [] { return H::hook() == 0; }, [] { return H::unhook(); }, false};
}

[[nodiscard]] bool setMainMenuHooks(bool enable) {
    static bool         hooked  = false;
    static MenuHookSlot slots[] = {
        makeMenuSlot<MainMenuOpenHook>("MainMenuScreenController::$onOpen"),
        MenuHookSlot{
                     "StartMenuScreenController::events", [] { return installStartMenuEventsHook(); },
                     [] { return uninstallStartMenuEventsHook(); },
                     false, },
        makeMenuSlot<StartMenuTickHook>("StartMenuScreenController::$tick"),
        makeMenuSlot<ScreenViewPointerLocationHook>("ScreenView::_handlePointerLocation"),
    };

    if (enable) {
        bool allInstalled = true;
        for (auto const& slot : slots) {
            allInstalled &= slot.installed;
        }
        if (hooked && allInstalled) return true;

        std::size_t const count = sizeof(slots) / sizeof(slots[0]);
        for (std::size_t i = 0; i < count; ++i) {
            if (slots[i].installed) continue;
            if (!slots[i].hook()) {
                ports::logError("Unable to install main menu hook {}", slots[i].name);
                for (std::size_t j = i; j-- > 0;) {
                    if (slots[j].installed && slots[j].unhook()) {
                        slots[j].installed = false;
                    }
                }
                hooked = false;
                return false;
            }
            slots[i].installed = true;
        }
        hooked = true;
        return true;
    }

    bool anyInstalled = false;
    for (auto const& slot : slots) {
        anyInstalled |= slot.installed;
    }
    if (!anyInstalled) {
        gEventControllers.clear();
        hooked = false;
        return true;
    }

    bool ok = true;
    for (std::size_t i = sizeof(slots) / sizeof(slots[0]); i-- > 0;) {
        if (slots[i].installed) {
            if (slots[i].unhook()) {
                slots[i].installed = false;
            } else {
                ports::logError("Unable to remove main menu hook {}", slots[i].name);
                ok = false;
            }
        }
    }
    if (!ok) return false;
    gEventControllers.clear();
    hooked = false;
    return true;
}

} // namespace

void hookMainMenu(bool enable) { (void)setMainMenuHooks(enable); }

} // namespace playback::screen
