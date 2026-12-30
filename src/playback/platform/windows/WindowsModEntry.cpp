// D3D12Compat must define the SDK type guards before MC's _HeaderOutputPredefine.h.
#include "playback/platform/windows/render/D3D12Hooks.h"

#include "playback/platform/windows/mc/Context.h"
#include "playback/Playback.h"
#include "playback/audio/AudioHooks.h"
#include "playback/configuration/ConfigStore.h"
#include "playback/core/i18n/I18n.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/ReplayMouseHook.h"
#include "playback/editor/graphics/SeekFreezeHooks.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/platform/windows/WindowsFfmpegRuntime.h"
#include "playback/platform/windows/audio/MemorySoundHooks.h"
#include "playback/platform/windows/hooks/BlockOverrideHooks.h"
#include "playback/platform/windows/hooks/GuiScaleHooks.h"
#include "playback/platform/windows/hooks/IdleDetectionHooks.h"
#include "playback/platform/windows/hooks/WindowsHookTeardown.h"
#include "playback/platform/windows/render/ImGuiRenderer.h"
#include "playback/platform/windows/render/WindowsReplayMouseHook.h"
#include "playback/platform/windows/runtime/ClientTickHooks.h"
#include "playback/platform/windows/runtime/command/Command.h"
#include "playback/platform/windows/screen/MainMenuHooks.h"
#include "playback/platform/windows/visuals/ReplayHudHooks.h"
#include "playback/platform/windows/visuals/ReplaySubjectHideHooks.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include "ll/api/mod/NativeMod.h"
#include "ll/api/mod/RegisterHelper.h"

namespace playback::platform::windows {
namespace graphics = playback::editor::graphics;
namespace recording {
bool hookNetwork(bool);
}

Playback& mc::activePlayback() {
    // LL can retry disable. Never run cross-TU worker or renderer cleanup under the loader lock.
    static auto& instance = *new Playback(game::activeContext());
    return instance;
}

bool mc::advanceShutdown() {
    auto& app = activePlayback();
    if (!app.isStopping()) return app.isSettled();
    auto& c = game::activeContext();
    if (!c.onOwner()) return false;
    if (c.editorContext) unbindEditor(c);
    auto status = app.stop();
    // The Windows capture queue is owned by the client thread. D3D drains separately at unhook.
    if (app.renderReleaseRequested()) {
        app.renderReleased(game::render::releaseRenderResources(c));
        status = app.stop();
    }
    if (auto* error = game::errorOf(status); error && error->code != game::ErrorCode::Busy)
        log::error(c, "Playback shutdown failed at {}: {}", error->primitive, error->reason);
    return game::isOk(status);
}

class WindowsModEntry final {
public:
    static WindowsModEntry& instance() {
        static auto& entry = *new WindowsModEntry;
        return entry;
    }

    ll::mod::NativeMod& getSelf() const { return *ll::mod::NativeMod::current(); }

    bool load() {
        auto& mod = getSelf();
        configuration::ensureWorkspaceDirectories(mod.getDataDir(), mod.getConfigDir());
        auto preference = game::system::readPreference(mContext, game::PreferenceFile::Config);
        auto* text = std::get_if<0>(&preference);
        if (!text || (*text && !configuration::parseConfigJson(**text, mConfig))) {
            log::error(mContext, "Unable to read Playback configuration");
            return false;
        }
        preloadBundledFfmpegDlls(mod.getModDir());
        auto result = i18n::loadDirectory(mod.getModDir() / "lang", mConfig.locale);
        if (!result.ok) log::warn(mContext, "Playback translations: {}", result.error);
        i18n::setActiveLocale(mConfig.locale);
        return true;
    }

    bool enable() try {
        if (mApp.isRunning() && !mDisabling) return true;
        if (mInstalled && !disable()) return false;
        mContext.owner = std::this_thread::get_id();
        mContext.renderer = &graphics::gImGuiRenderer;
        mInstalled = true;
        if (!mCommands) {
            playback::runtime::command::registerPlaybackCommand();
            playback::runtime::command::registerRecordCommand(mConfig.command.record);
            mCommands = true;
        }
        if (!installHooks()) return false;
        auto status = mApp.start();
        if (auto* error = game::errorOf(status)) {
            log::error(mContext, "Playback start failed at {}: {}", error->primitive, error->reason);
            return rollback();
        }
        if (auto b = mApp.editorBinding()) {
            mc::bindEditor(mContext, b->recorder, b->editorContext, b->recordingVm, b->editorVm, b->editorRoot);
        } else {
            log::error(mContext, "Playback started without an editor binding");
            return rollback();
        }
        exporting::startEncoderDetection();
        return true;
    } catch (std::exception const& e) {
        log::error(mContext, "Playback enable failed: {}", e.what());
        return rollback();
    }

    bool disable() {
        if (!mInstalled) return true;
        if (!mContext.onOwner()) return false;
        mDisabling = true;
        exporting::stopEncoderDetection();
        graphics::setReplayMouseInputActive(false);
        // Detach and drain before client updates can drive destruction of runtime owners.
        if (!mHooksRemoved && !removeHooks()) return false;
        mHooksRemoved = true;
        (void)mApp.requestStop();
        // With client updates detached, each disable retry pumps outstanding work.
        if (mApp.isStopping()) {
            game::native::pump(mContext);
            if (!mc::advanceShutdown()) return false;
        }
        exporting::shutdownEncoderDetection();
        mContext.renderer = nullptr;
        mContext.networkHandler = nullptr;
        mContext.screenModel.reset();
        mHooksRemoved = false;
        mDisabling = false;
        mInstalled = false;
        return true;
    }

    bool unload() { return disable(); }

private:
    bool rollback() {
        if (!disable()) log::error(mContext, "Playback rollback pending; retry disable before unload");
        return false;
    }

    bool installHooks() {
        if (!playback::runtime::hookClientTick(true) || !recording::hookNetwork(true)
            || !graphics::hookRendererInit(true) || !graphics::hookD3D12(true) || !graphics::hookReplayMouse(true)
            || !screen::hookMainMenu(true) || !visuals::tryHookReplayEntityVisibility(true)) {
            log::error(mContext, "Unable to install required Windows hooks");
            return rollback();
        }
        screen::setRecordingIndicatorPosition(mConfig.record.indicatorPosition);
        // These installers warn separately for each unavailable control.
        screen::hookRecordControls(true);
        visuals::installReplayHudHooks();
        visuals::hookReplayHudVisibility(true);
        if (visuals::hookReplayWorldEnv(true)) {
            visuals::setReplaySolidSkySupportProbe(&visuals::isPcSolidSkyRendererSupported);
        } else {
            log::warn(mContext, "Replay world environment hooks unavailable");
        }
        if (!graphics::hookCameraRender(true)) log::warn(mContext, "Camera render hooks unavailable");
        if (!graphics::hookSeekFreeze(true)) log::warn(mContext, "Seek freeze unavailable");
        if (!exporting::hookGuiScale(true)) log::warn(mContext, "GUI scale override unavailable");
        if (!exporting::hookIdleDetection(true)) log::warn(mContext, "Idle detection guard unavailable");
        if (!visuals::hookReplaySubjectHide(true, visuals::SubjectHideReason::Session)) {
            log::warn(mContext, "Replay subject hide hooks unavailable");
        }
        if (!exporting::hookOfflineRenderClock(true)) log::warn(mContext, "Offline render clock unavailable");
        if (!audio::hooks::install()) log::warn(mContext, "FMOD capture unavailable");
        if (!audio::hookMemorySounds(true)) log::warn(mContext, "Memory sound capture unavailable");
        if (!hooks::hookBlockOverrideCapture(true)) log::warn(mContext, "Block override capture unavailable");
        return true;
    }

    bool removeHooks() {
        bool ok = hooks::hookBlockOverrideCapture(false);
        ok &= audio::hookMemorySounds(false);
        ok &= tryUnhookWindowsAudioHooks();
        ok &= exporting::hookOfflineRenderClock(false);
        ok &= visuals::hookReplaySubjectHide(false, visuals::SubjectHideReason::Session);
        ok &= tryUnhookOfflineRenderTime();
        ok &= exporting::hookIdleDetection(false);
        ok &= exporting::hookGuiScale(false);
        ok &= graphics::hookSeekFreeze(false);
        ok &= graphics::hookCameraRender(false);
        visuals::setReplaySolidSkySupportProbe(nullptr);
        ok &= visuals::hookReplayWorldEnv(false);
        ok &= tryUnhookReplayHudVisibility();
        ok &= tryUnhookReplayHud();
        ok &= tryUnhookReplayAttachables();
        ok &= tryUnhookReplayFirstPersonHands();
        ok &= tryUnhookRecordControls();
        ok &= visuals::tryHookReplayEntityVisibility(false);
        ok &= screen::hookMainMenu(false);
        ok &= graphics::hookReplayMouse(false);
        ok &= graphics::hookD3D12(false);
        ok &= graphics::hookRendererInit(false);
        ok &= recording::hookNetwork(false);
        ok &= playback::runtime::hookClientTick(false);
        if (!ok) log::error(mContext, "Windows hooks still active; refusing unload");
        return ok;
    }

    game::Context& mContext = game::activeContext();
    Playback& mApp = mc::activePlayback();
    configuration::Config mConfig;
    bool mInstalled{}, mCommands{}, mDisabling{}, mHooksRemoved{};
};

std::optional<std::string> modVersion() {
    auto const& version = WindowsModEntry::instance().getSelf().getManifest().version;
    if (!version) return std::nullopt;
    return version->to_string();
}
} // namespace playback::platform::windows

LL_REGISTER_MOD(playback::platform::windows::WindowsModEntry, playback::platform::windows::WindowsModEntry::instance());
