#include "playback/platform/windows/screen/MainMenuHooks.h"

#include "playback/Playback.h"
#include "playback/state/EditorContext.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/utils/Log.h"
#include "playback/profiles/ActiveProfile.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/gui/ViewRequest.h"
#include "mc/client/gui/controls/UIPropertyBag.h"
#include "mc/client/gui/screens/ScreenView.h"
#include "mc/client/gui/screens/controllers/MainMenuScreenController.h"
#include "mc/client/gui/screens/controllers/MinecraftScreenController.h"
#include "mc/client/gui/screens/controllers/StartMenuScreenController.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>

namespace playback::screen {

namespace {

detail::ScreenCallbackGate                       gMenuCallbacks;
std::atomic<std::weak_ptr<MinecraftScreenModel>> gMenuModel;

bool browserVisible() {
    auto& c = game::activeContext();
    return c.onOwner() && c.editorContext && c.editorContext->snapshot().browser.visible;
}

struct MenuBindings {
    std::mutex                                     mutex;
    std::unordered_set<MinecraftScreenController*> controllers;
};

// Handler destruction can run during process shutdown, after other DLL statics.
MenuBindings& menuBindings() {
    static auto& bindings = *new MenuBindings;
    return bindings;
}

struct MenuBinding {
    detail::ScreenCallbackGate::Lease retained = gMenuCallbacks.acquireRetained();
    MinecraftScreenController*        controller{};

    ~MenuBinding() {
        if (!controller) return;
        auto&           bindings = menuBindings();
        std::lock_guard lock(bindings.mutex);
        bindings.controllers.erase(controller);
    }
};

bool hasEvents(MinecraftScreenController& ctrl) {
    auto&           bindings = menuBindings();
    std::lock_guard lock(bindings.mutex);
    return bindings.controllers.contains(&ctrl);
}

constexpr std::string_view kButtonOpenReplays      = "button.playback_open_replays";
constexpr auto             kConsumeAndRefreshFocus = static_cast<::ui::ViewRequest>(
    static_cast<uint>(::ui::ViewRequest::ConsumeEvent) | static_cast<uint>(::ui::ViewRequest::DelayedFocusRefresh)
);

void ensureEvents(MinecraftScreenController& ctrl) {
    // The controller owns the move-only handler. Its last capture releases the
    // address on destruction/replacement, even if registration throws or fails.
    auto binding = std::make_shared<MenuBinding>();
    {
        auto&           bindings = menuBindings();
        std::lock_guard lock(bindings.mutex);
        if (!bindings.controllers.insert(&ctrl).second) return;
        binding->controller = &ctrl;
    }
    ctrl.registerButtonPressedHandler(ctrl._getNameId(std::string(kButtonOpenReplays)), [binding](UIPropertyBag*) {
        auto call = binding->retained.enterCall();
        if (!call) return ::ui::ViewRequest::None;
        auto& c = game::activeContext();
        if (c.onOwner() && c.editorContext && platform::windows::mc::activePlayback().isRunning())
            c.editorContext->submit({state::EditorActionType::OpenReplayBrowser});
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
        auto registration = gMenuCallbacks.enterCall();
        this->origin();
        if (registration) ensureEvents(*this);
    }
};

// 26.40+ inlined _registerEventHandlers into StartMenuScreenController's constructor; hook $onCreation instead.
template <typename T = ::StartMenuScreenController>
struct StartMenuOnCreationHook
: game::MemberHookBase<StartMenuOnCreationHook<T>, T, ll::memory::HookPriority::Normal, void()> {
    using Base = game::MemberHookBase<StartMenuOnCreationHook<T>, T, ll::memory::HookPriority::Normal, void()>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::$onCreation; }

    void detour() {
        auto registration = gMenuCallbacks.enterCall();
        this->origin();
        if (registration) ensureEvents(*this);
    }
};

template <typename T = ::StartMenuScreenController>
bool installStartMenuEventsHook() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        return false;
    } else if constexpr (HasStartMenuRegisterEventHandlers<T>) {
        return StartMenuRegisterEventsHook<T>::hook() == 0;
    } else if constexpr (HasStartMenuOnCreation<T>) {
        return StartMenuOnCreationHook<T>::hook() == 0;
    } else {
        return false;
    }
}

template <typename T = ::StartMenuScreenController>
bool uninstallStartMenuEventsHook() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        return false;
    } else if constexpr (HasStartMenuRegisterEventHandlers<T>) {
        return StartMenuRegisterEventsHook<T>::unhook();
    } else if constexpr (HasStartMenuOnCreation<T>) {
        return StartMenuOnCreationHook<T>::unhook();
    } else {
        return false;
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
    auto registration = gMenuCallbacks.enterCall();
    origin();
    if (registration) ensureEvents(*this);
}

LL_TYPE_INSTANCE_HOOK(
    StartMenuTickHook,
    ll::memory::HookPriority::Normal,
    StartMenuScreenController,
    &StartMenuScreenController::$tick,
    ::ui::DirtyFlag
) {
    auto call = gMenuCallbacks.enterCall();
    if (!call) return origin();
    auto& c = game::activeContext();
    if (c.onOwner() && hasEvents(*this)) {
        std::shared_ptr<MinecraftScreenModel> const& model = mMinecraftScreenModel;
        c.screenModel = model;
        if (!c.levelIdentity) c.networkHandler = nullptr;
        gMenuModel.store(model);
    } else {
        gMenuModel.store({});
    }
    setSuspendInput(browserVisible());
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
    auto call = gMenuCallbacks.enterCall();
    if (call && browserVisible()) return;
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

} // namespace

bool isMainMenuHooksReady() noexcept {
    auto call = gMenuCallbacks.enterCall();
    if (!call) return false;
    return !gMenuModel.load().expired();
}

bool hookMainMenu(bool enable) {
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
        if (gMenuCallbacks.active()) return true;
        if (!gMenuCallbacks.idle()) return false;
        for (auto& slot : slots) {
            if (slot.installed) continue;
            if (!slot.hook()) {
                log::error(game::activeContext(), "Unable to install main menu hook {}", slot.name);
                if (!hookMainMenu(false)) log::error(game::activeContext(), "Incomplete main menu hook rollback");
                return false;
            }
            slot.installed = true;
        }
        gMenuCallbacks.open();
        return true;
    }

    // Disable readiness before draining callbacks retained by native screens.
    gMenuCallbacks.close();
    bool ok = true;
    for (std::size_t i = sizeof(slots) / sizeof(slots[0]); i-- > 0;) {
        if (slots[i].installed) {
            if (slots[i].unhook()) {
                slots[i].installed = false;
            } else {
                log::error(game::activeContext(), "Unable to remove main menu hook {}", slots[i].name);
                ok = false;
            }
        }
    }
    if (!gMenuCallbacks.waitCallsIdle() || !ok) return false;
    game::activeContext().screenModel.reset();
    gMenuModel.store({});
    return true;
}

} // namespace playback::screen
