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
std::atomic<replay::IWindowsReplayHookBridge*>   gMenuBridge{nullptr};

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
    detail::ScreenCallbackGate::Lease retained{gMenuCallbacks};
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
        detail::ScreenCallbackGate::Lease call(binding->retained);
        if (!call) return ::ui::ViewRequest::None;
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
        detail::ScreenCallbackGate::Lease registration(gMenuCallbacks);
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
        detail::ScreenCallbackGate::Lease registration(gMenuCallbacks);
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
    detail::ScreenCallbackGate::Lease registration(gMenuCallbacks);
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
    detail::ScreenCallbackGate::Lease call(gMenuCallbacks);
    if (!call) return origin();
    auto* bridge = replay::tryActiveReplayHookBridge();
    if (bridge && hasEvents(*this)) {
        std::shared_ptr<MinecraftScreenModel> const& model = mMinecraftScreenModel;
        bridge->setMinecraftScreenModel(model);
        gMenuModel.store(model);
        gMenuBridge.store(bridge);
    } else {
        gMenuBridge.store(nullptr);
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
    detail::ScreenCallbackGate::Lease call(gMenuCallbacks);
    if (call && editor::isReplayBrowserVisible()) return;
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
    detail::ScreenCallbackGate::Lease call(gMenuCallbacks);
    if (!call) return false;
    auto* bridge = replay::tryActiveReplayHookBridge();
    return bridge && bridge == gMenuBridge.load() && !gMenuModel.load().expired();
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
                ports::logError("Unable to install main menu hook {}", slot.name);
                if (!hookMainMenu(false)) ports::logError("Incomplete main menu hook rollback");
                return false;
            }
            slot.installed = true;
        }
        gMenuCallbacks.open();
        return true;
    }

    // Disable readiness during partial teardown, but keep the bridge for a retry or rollback.
    gMenuCallbacks.close();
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
    if (!ok || !gMenuCallbacks.idle()) return false;
    gMenuBridge.store(nullptr);
    gMenuModel.store({});
    return true;
}

} // namespace playback::screen
