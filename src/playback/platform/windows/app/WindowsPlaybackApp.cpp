#include "playback/platform/windows/app/WindowsPlaybackApp.h"

#include "playback/app/PlaybackUiHost.h"
#include "playback/audio/AudioHooks.h"
#include "playback/audio/ExportAudioCapture.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/configuration/ConfigStore.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/i18n/I18n.h"
#include "playback/editor/ReplayUI.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/SeekFreezeHooks.h"
#include "playback/exporting/ExportEcoMode.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/exporting/OfflineRenderTimeHooks.h"
#include "playback/game/sym/GameSymbols.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/platform/windows/audio/MemorySoundHooks.h"
#include "playback/platform/windows/editor/WindowsReplayUI.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/hooks/GuiScaleHooks.h"
#include "playback/platform/windows/hooks/IdleDetectionHooks.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"
#include "playback/platform/windows/runtime/ClientTickHooks.h"
#include "playback/platform/windows/runtime/command/Command.h"
#include "playback/platform/windows/screen/MainMenuHooks.h"
#include "playback/platform/windows/visuals/ReplayAttachableHooks.h"
#include "playback/platform/windows/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/platform/windows/visuals/ReplaySubjectHideHooks.h"
#include "playback/ports/AudioFileDecoder.h"
#include "playback/ports/GameAudioGainStage.h"
#include "playback/ports/IPreferencesStore.h"
#include "playback/ports/IReplaySession.h"
#include "playback/ports/ImageCodec.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PcmAudioOutput.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ProcessIdentity.h"
#include "playback/ports/ScopedPortRegistration.h"
#include "playback/ports/ZipArchive.h"
#include "playback/profiles/TargetProfile.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/state/recording/RecordingViewModel.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayHudHooks.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include "ll/api/event/EventBus.h"
#include "ll/api/event/client/ClientCancelJoinLevelEvent.h"
#include "ll/api/event/client/ClientExitLevelEvent.h"
#include "ll/api/event/client/ClientJoinLevelEvent.h"
#include "ll/api/event/client/ClientStartJoinLevelEvent.h"
#include "ll/api/event/command/ClientCommandRegisterEvent.h"

#ifdef DEBUG
#include "ll/api/io/LogLevel.h"
#include "ll/api/io/Logger.h"
#endif

#include "mc/world/level/Level.h"

#include <filesystem>
#include <string_view>
#include <system_error>
#include <utility>

namespace playback::platform::windows::app {

namespace editor  = ::playback::editor;
namespace replay  = ::playback::replay;
namespace runtime = ::playback::runtime;

namespace {

[[nodiscard]] std::string_view inputModeName(ports::InputMode mode) noexcept {
    switch (mode) {
    case ports::InputMode::MouseKeyboard:
        return "mouse_keyboard";
    case ports::InputMode::Touch:
        return "touch";
    case ports::InputMode::Gamepad:
        return "gamepad";
    }
    return "unknown";
}

void configureLogLevel(Playback& owner) {
#ifdef DEBUG
    owner.getSelf().getLogger().setLevel(ll::io::LogLevel::Debug);
#else
    (void)owner;
#endif
}

void registerPlatformPorts(platform::PlatformBundle const& bundle) {
    if (bundle.host && ports::tryPlatformHost() != bundle.host.get()) {
        ports::setPlatformHost(bundle.host.get());
    }
    if (bundle.zipArchive && ports::tryZipArchive() != bundle.zipArchive.get()) {
        ports::setZipArchive(bundle.zipArchive.get());
    }
    if (bundle.imageCodec && ports::tryImageCodec() != bundle.imageCodec.get()) {
        ports::setImageCodec(bundle.imageCodec.get());
    }
    if (bundle.audioFileDecoder && ports::tryAudioFileDecoder() != bundle.audioFileDecoder.get()) {
        ports::setAudioFileDecoder(bundle.audioFileDecoder.get());
    }
    if (bundle.preferencesStore && ports::tryPreferencesStore() != bundle.preferencesStore.get()) {
        ports::setPreferencesStore(bundle.preferencesStore.get());
    }
    if (bundle.processIdentity && ports::tryProcessIdentity() != bundle.processIdentity.get()) {
        ports::setProcessIdentity(bundle.processIdentity.get());
    }
    if (bundle.pcmAudioOutput && ports::tryPcmAudioOutput() != bundle.pcmAudioOutput.get()) {
        ports::setPcmAudioOutput(bundle.pcmAudioOutput.get());
    }
    if (bundle.gameAudioGainStage && ports::tryGameAudioGainStage() != bundle.gameAudioGainStage.get()) {
        ports::setGameAudioGainStage(bundle.gameAudioGainStage.get());
    }
    if (bundle.packetCodec && ports::tryPacketCodec() != bundle.packetCodec.get()) {
        ports::setPacketCodec(bundle.packetCodec.get());
    }
}

void unbindEditorCallbacks() {
    editor::setThumbnailCaptureProviderSink({});
    editor::bindEditorApp(nullptr, nullptr, nullptr, nullptr, nullptr);
}

void unregisterPlatformPorts(platform::PlatformBundle const& bundle) {
    ports::unregisterPortIfOwner(bundle.packetCodec.get(), &ports::tryPacketCodec, &ports::setPacketCodec);
    ports::unregisterPortIfOwner(
        bundle.gameAudioGainStage.get(),
        &ports::tryGameAudioGainStage,
        &ports::setGameAudioGainStage
    );
    ports::unregisterPortIfOwner(bundle.pcmAudioOutput.get(), &ports::tryPcmAudioOutput, &ports::setPcmAudioOutput);
    ports::unregisterPortIfOwner(bundle.processIdentity.get(), &ports::tryProcessIdentity, &ports::setProcessIdentity);
    ports::unregisterPortIfOwner(
        bundle.preferencesStore.get(),
        &ports::tryPreferencesStore,
        &ports::setPreferencesStore
    );
    ports::unregisterPortIfOwner(
        bundle.audioFileDecoder.get(),
        &ports::tryAudioFileDecoder,
        &ports::setAudioFileDecoder
    );
    ports::unregisterPortIfOwner(bundle.imageCodec.get(), &ports::tryImageCodec, &ports::setImageCodec);
    ports::unregisterPortIfOwner(bundle.zipArchive.get(), &ports::tryZipArchive, &ports::setZipArchive);
    ports::unregisterPortIfOwner(bundle.host.get(), &ports::tryPlatformHost, &ports::setPlatformHost);
}

} // namespace

WindowsPlaybackApp::WindowsPlaybackApp(Playback& owner, platform::PlatformBundle platformBundle)
: mOwner(owner),
  mPlatformBundle(std::move(platformBundle)) {
    registerPlatformPorts(mPlatformBundle);
}

WindowsPlaybackApp::~WindowsPlaybackApp() {
    if (mShutDown) return;

    unbindEditorCallbacks();
    visuals::setReplaySolidSkySupportProbe(nullptr);

    // CRITICAL Windows exit-safety:
    // During normal disable()/unhook(), mEditorRuntime is explicitly detached before mPlatformBundle ports are
    // unregistered. If ~WindowsPlaybackApp() runs during abrupt process exit without disable() (e.g. window close /
    // ExitProcess), the OS may have already killed worker threads and destroyed statics in other translation units.
    // Calling ~EditorController() on a potentially live export or session in that state can deadlock or touch dead
    // statics, so releaseForAbruptExit() intentionally preserves the exit-safety guarantee when mActiveRuntime is still
    // true.
    if (mActiveRuntime) {
        mEditorRuntime.releaseForAbruptExit();
        (void)mPlatformBundle.recordingHost.release();
        (void)mReplaySessionAdapter.release();
    } else {
        detachEditorRuntime();
        mPlatformBundle.recordingHost.reset();
        if (mPlatformBundle.gameAudioGainStage) mPlatformBundle.gameAudioGainStage->reset();
    }

    unregisterPlatformPorts(mPlatformBundle);
}

configuration::Config& WindowsPlaybackApp::config() { return mConfig; }

std::set<ll::event::ListenerPtr>& WindowsPlaybackApp::eventListeners() { return mEventListeners; }

void WindowsPlaybackApp::setupCommands() {
    auto& commandConfig = mConfig.command;

    runtime::command::registerPlaybackCommand();
    runtime::command::registerRecordCommand(commandConfig.record);
}

bool WindowsPlaybackApp::hook() {
    if (mRuntimeInstalled) return true;

    if (!screen::hookMainMenu(true)) {
        ports::logError("Unable to install required main menu hooks");
        return false;
    }
    auto rollbackMenuAndIdle = [] {
        if (!exporting::hookIdleDetection(false)) ports::logError("Unable to roll back the idle detection guard");
        if (!screen::hookMainMenu(false)) ports::logError("Unable to roll back main menu hooks");
    };
    if (!exporting::hookIdleDetection(true)) {
        ports::logWarn("Unable to install the idle detection guard; video export is disabled");
    }
    ports::logDebug("Offline render hooks deferred until video export starts");
    auto* recordingHost = mPlatformBundle.recordingHost.get();
    if (recordingHost && !recordingHost->hookNetwork(true)) {
        rollbackMenuAndIdle();
        return false;
    }
    if (!runtime::hookClientTick(true)) {
        if (recordingHost && !recordingHost->hookNetwork(false)) {
            ports::logError("Unable to roll back replay network hooks after client tick hook failure");
        }
        rollbackMenuAndIdle();
        return false;
    }
    mCameraRenderInstalled = editor::graphics::hookCameraRender(true);
    if (!mCameraRenderInstalled) {
        ports::logWarn("Unable to install camera render hooks; camera timelines are disabled");
    }
    mGuiScaleInstalled = exporting::hookGuiScale(true);
    if (!mGuiScaleInstalled) {
        ports::logWarn("Unable to install the GUI scale override; exports will leave the UI scale to the game");
    }
    if (!editor::graphics::hookSeekFreeze(true)) {
        ports::logWarn("Unable to install the seek freeze hook; seeks will show catch-up frames");
    }
    if (!audio::hooks::install() || !audio::exportcap::install()) {
        ports::logWarn("Unable to install FMOD game audio capture; game audio export is disabled");
    }
    if (!audio::hookMemorySounds(true)) {
        ports::logWarn(
            "Unable to install memory sound hooks; custom in-memory sounds will not be recorded or replayed"
        );
    }
    screen::hookRecordControls(true);
    visuals::hookReplayHudVisibility(true);
    if (visuals::hookReplayWorldEnv(true)) {
        visuals::setReplaySolidSkySupportProbe(&visuals::isPcSolidSkyRendererSupported);
    } else {
        visuals::setReplaySolidSkySupportProbe(nullptr);
        ports::logWarn("Unable to install replay world environment hooks");
    }

    mEventListeners.emplace(
        ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientCommandRegisterEvent>([this](auto&&) {
            setupCommands();
        })
    );
    mEventListeners.emplace(
        ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientStartJoinLevelEvent>([this](auto&&) {
            if (auto* bridge = replay::tryActiveReplayHookBridge()) {
                bridge->onLevelStartJoin();
            }
            if (mPlatformBundle.recordingHost) mPlatformBundle.recordingHost->onLevelStartJoin();
            mLevelId.clear();
            mMode.store(PlaybackMode::Unknown);
        })
    );
    mEventListeners.emplace(
        ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientCancelJoinLevelEvent>([](auto&&) {
            if (auto* bridge = replay::tryActiveReplayHookBridge()) {
                bridge->onLevelJoinCancelled();
            }
        })
    );
    mEventListeners.emplace(
        ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientJoinLevelEvent>(
            [this](ll::event::ClientJoinLevelEvent& event) {
                if (auto* bridge = replay::tryActiveReplayHookBridge()) {
                    bridge->onLevelJoined(event.player());
                }
                refreshMode(event.player().getLevel());
                if (mPlatformBundle.recordingHost)
                    mPlatformBundle.recordingHost->onLevelJoined(event.player().getLevel());
            }
        )
    );
    mEventListeners.emplace(
        ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientExitLevelEvent>([this](auto&&) {
            if (auto* bridge = replay::tryActiveReplayHookBridge()) {
                bridge->onLevelExit();
            }
            if (mPlatformBundle.recordingHost) mPlatformBundle.recordingHost->onLevelExit();
            mLevelId.clear();
            mMode.store(PlaybackMode::Unknown);
        })
    );
    mRuntimeInstalled = true;
    mActiveRuntime    = true;
    return true;
}

bool WindowsPlaybackApp::unhook() {
    if (!mRuntimeInstalled) return true;

    if (mGuiScaleInstalled && !exporting::hookGuiScale(false)) return false;
    if (mCameraRenderInstalled && !editor::graphics::hookCameraRender(false)) {
        bool guiScaleRestored = !mGuiScaleInstalled || exporting::hookGuiScale(true);
        ports::logError("Unable to remove camera render hooks (GUI scale restoration={})", guiScaleRestored);
        return false;
    }
    if (!runtime::hookClientTick(false)) {
        bool cameraRestored   = !mCameraRenderInstalled || editor::graphics::hookCameraRender(true);
        bool guiScaleRestored = !mGuiScaleInstalled || exporting::hookGuiScale(true);
        ports::logError(
            "Unable to remove client tick hooks (camera hook restoration={}, GUI scale restoration={})",
            cameraRestored,
            guiScaleRestored
        );
        return false;
    }
    auto* recordingHost = mPlatformBundle.recordingHost.get();
    if (recordingHost && !recordingHost->hookNetwork(false)) {
        bool tickRestored     = runtime::hookClientTick(true);
        bool cameraRestored   = !mCameraRenderInstalled || editor::graphics::hookCameraRender(true);
        bool guiScaleRestored = !mGuiScaleInstalled || exporting::hookGuiScale(true);
        ports::logError(
            "Unable to remove replay network hooks; client tick hook restoration={}, camera hook restoration={}, "
            "GUI scale restoration={}",
            tickRestored,
            cameraRestored,
            guiScaleRestored
        );
        return false;
    }
    if (!editor::hookReplayUI(false)) {
        bool uiRestored       = editor::hookReplayUI(true);
        bool networkRestored  = !recordingHost || recordingHost->hookNetwork(true);
        bool tickRestored     = runtime::hookClientTick(true);
        bool cameraRestored   = !mCameraRenderInstalled || editor::graphics::hookCameraRender(true);
        bool guiScaleRestored = !mGuiScaleInstalled || exporting::hookGuiScale(true);
        ports::logError(
            "Unable to remove replay UI hooks (ui restoration={}, network restoration={}, "
            "client tick restoration={}, camera hook restoration={}, GUI scale restoration={})",
            uiRestored,
            networkRestored,
            tickRestored,
            cameraRestored,
            guiScaleRestored
        );
        return false;
    }
    if (!exporting::hookOfflineRenderClock(false)) {
        bool uiRestored       = editor::hookReplayUI(true);
        bool networkRestored  = !recordingHost || recordingHost->hookNetwork(true);
        bool tickRestored     = runtime::hookClientTick(true);
        bool cameraRestored   = !mCameraRenderInstalled || editor::graphics::hookCameraRender(true);
        bool guiScaleRestored = !mGuiScaleInstalled || exporting::hookGuiScale(true);
        ports::logError(
            "Unable to remove export-scoped offline render hooks during shutdown "
            "(ui restoration={}, network restoration={}, client tick restoration={}, "
            "camera hook restoration={}, GUI scale restoration={})",
            uiRestored,
            networkRestored,
            tickRestored,
            cameraRestored,
            guiScaleRestored
        );
        return false;
    }
    exporting::releaseOfflineRenderTimeHooks();
    // The replay session installs these for its whole lifetime; release them with the mod.
    visuals::hookReplayFirstPersonHands(false, visuals::SubjectHideReason::Session);
    visuals::hookReplayAttachables(false, visuals::SubjectHideReason::Session);
    visuals::hookReplaySubjectHide(false, visuals::SubjectHideReason::Session);
    visuals::releaseReplayContainerKeepOpen();
    visuals::releaseReplayHudHooks();
    bool const idleRemoved = exporting::hookIdleDetection(false);
    if (!idleRemoved || !screen::hookMainMenu(false)) {
        if (idleRemoved) {
            if (!screen::hookMainMenu(true)) ports::logError("Unable to restore main menu hooks");
            if (!exporting::hookIdleDetection(true)) ports::logError("Unable to restore the idle detection guard");
        }
        bool uiRestored       = editor::hookReplayUI(true);
        bool networkRestored  = !recordingHost || recordingHost->hookNetwork(true);
        bool tickRestored     = runtime::hookClientTick(true);
        bool cameraRestored   = !mCameraRenderInstalled || editor::graphics::hookCameraRender(true);
        bool guiScaleRestored = !mGuiScaleInstalled || exporting::hookGuiScale(true);
        ports::logError(
            "Unable to remove {} (UI restoration={}, network restoration={}, client tick "
            "restoration={}, camera hook restoration={}, GUI scale restoration={})",
            idleRemoved ? "main menu hooks" : "the idle detection guard",
            uiRestored,
            networkRestored,
            tickRestored,
            cameraRestored,
            guiScaleRestored
        );
        return false;
    }

    if (!editor::graphics::hookSeekFreeze(false)) {
        ports::logWarn("Unable to remove the seek freeze hook during shutdown");
    }
    visuals::setReplaySolidSkySupportProbe(nullptr);
    visuals::hookReplayWorldEnv(false);
    visuals::hookReplayHudVisibility(false);
    screen::hookRecordControls(false);
    mEventListeners.clear();
    unbindEditorCallbacks();
    platform::windows::editor::resetWindowsReplayUIBindings();
    if (mReplaySessionAdapter) mReplaySessionAdapter->resetExport();
    if (recordingHost) recordingHost->prepareForDisable();
    detachEditorRuntime();
    if (mPlatformBundle.gameAudioGainStage) mPlatformBundle.gameAudioGainStage->reset();
    (void)audio::hookMemorySounds(false);
    audio::exportcap::uninstall();
    audio::hooks::uninstall();
    mLevelId.clear();
    mMode.store(PlaybackMode::Unknown);
    mCameraRenderInstalled = false;
    mGuiScaleInstalled     = false;
    mRuntimeInstalled      = false;
    mActiveRuntime         = false;
    return true;
}

bool WindowsPlaybackApp::refreshMode() {
    auto level = playback::game::clientLevel();
    if (!level) {
        if (mMode.load() != PlaybackMode::Unknown) {
            mLevelId.clear();
            mMode.store(PlaybackMode::Unknown);
        }
        return false;
    }

    refreshMode(level.value());
    return mMode.load() != PlaybackMode::Unknown;
}

void WindowsPlaybackApp::refreshMode(Level& level) {
    auto const& levelId = level.getLevelId();
    if (levelId.empty()) return;

    auto mode = replay::isReplayLevel(level) ? PlaybackMode::Replay : PlaybackMode::Record;

    if (mLevelId != levelId) {
        mLevelId = levelId;
    }

    mMode.store(mode);
}

PlaybackMode WindowsPlaybackApp::mode() const { return mMode.load(); }

bool WindowsPlaybackApp::isReplayMode() const { return mMode.load() == PlaybackMode::Replay; }

void WindowsPlaybackApp::attachEditorRuntime() {
    if (!mReplaySessionAdapter && mPlatformBundle.createReplaySession) {
        mReplaySessionAdapter = mPlatformBundle.createReplaySession();
    }
    auto* recordingHost = mPlatformBundle.recordingHost.get();
    if (recordingHost) {
        editor::setThumbnailCaptureProviderSink([recordingHost](visuals::ReplayThumbnailCaptureProvider* provider) {
            recordingHost->setThumbnailCaptureProvider(provider);
        });
    }
    if (mReplaySessionAdapter) {
        mEditorRuntime.attach(
            *mReplaySessionAdapter,
            recordingHost ? recordingHost->recordingSession() : nullptr,
            playback::app::PlaybackUiHost::makeDefaultRuntimeCallbacks(),
            /*initializeEditorVm=*/false,
            mPlatformBundle.preferencesStore.get()
        );
    }
    editor::bindEditorApp(
        mEditorRuntime.context(),
        mEditorRuntime.controller(),
        mEditorRuntime.browserViewModel(),
        mEditorRuntime.recordingViewModel(),
        mEditorRuntime.editorViewModel()
    );
    mActiveRuntime = true;
}

void WindowsPlaybackApp::detachEditorRuntime() {
    // Join decoder work while the registered platform ports and session are still alive.
    audio::external::shutdownPreview();
    audio::external::shutdownAudioCache();
    mEditorRuntime.detach(false);
    // Destroy session adapter after mEditorRuntime.detach() because EditorController holds a reference to it.
    mReplaySessionAdapter.reset();
}

void WindowsPlaybackApp::logStartupDiagnostics() {
    if (mDiagnosticsLogged) return;
    mDiagnosticsLogged = true;

    auto const& profile        = profiles::activeTargetProfile();
    bool const  peVerified     = game::sym::verifiedGameImageBase() != 0;
    auto const  platformTraits = ports::platformHost().traits();

    ports::logInfo(
        "Playback startup: target_id={}, mc_version={}, pe_fingerprint_verified={}, default_input_mode={}",
        profile.targetId,
        profile.mcVersion,
        peVerified ? "true" : "false",
        inputModeName(platformTraits.defaultInputMode)
    );
}

bool WindowsPlaybackApp::load() {
    configureLogLevel(mOwner);

    auto const configDir  = mOwner.getSelf().getConfigDir();
    auto const configPath = configDir / "config.json";
    configuration::ensureWorkspaceDirectories(mOwner.getSelf().getDataDir(), configDir);
    if (!configuration::loadConfigFile(configPath, mConfig)) {
        std::error_code ec;
        if (!std::filesystem::exists(configPath, ec)) {
            if (!configuration::saveConfigFile(configPath, mConfig)) {
                ports::logWarn("Unable to write default config.json");
            }
        } else {
            ports::logWarn("config.json exists but could not be parsed; keeping the file and using defaults");
        }
    }

    if (mPlatformBundle.preferencesStore) {
        auto const replayPrefs                    = mPlatformBundle.preferencesStore->loadReplayPreferences();
        mConfig.replay.disableServerResourcePacks = replayPrefs.disableServerResourcePacks;
        mConfig.replay.ignoredCustomPackets       = replayPrefs.ignoredCustomPackets;
        packet::setIgnoredCustomPackets(mConfig.replay.ignoredCustomPackets);
        screen::setRecordingIndicatorPosition(mPlatformBundle.preferencesStore->loadRecordingIndicator());
    }

    if (auto result = playback::i18n::loadDirectory(mOwner.getSelf().getLangDir(), mConfig.locale); !result.ok) {
        ports::logError("Failed to load I18n: {}", result.error);
    }

    platform::windows::editor::installWindowsReplayUIBindings();
    if (!editor::hookReplayUIRendererInit(true)) {
        ports::logError("Unable to install the early D3D12 renderer hook; the replay timeline may be unavailable");
    }
    if (!hook()) {
        if (!editor::hookReplayUIRendererInit(false)) {
            ports::logError("Unable to roll back the early D3D12 renderer hook after runtime hook failure");
        } else {
            platform::windows::editor::resetWindowsReplayUIBindings();
        }
        ports::logError("Playback cannot load because its required network hooks are unavailable");
        return false;
    }
    return true;
}

bool WindowsPlaybackApp::enable() {
    mShutDown = false;
    registerPlatformPorts(mPlatformBundle);
    audio::external::startupAudioCache();
    audio::external::startupPreview();
    ports::logDebug("Recording replays for Minecraft {}", core::format::PlaybackMeta::currentGameVersion());
    logStartupDiagnostics();
    if (mPlatformBundle.recordingHost) {
        mPlatformBundle.recordingHost->attachForEnable([this] { return isReplayMode(); });
    }
    if (!hook()) {
        if (auto* vm = mEditorRuntime.recordingViewModel()) {
            vm->setSession(nullptr);
        }
        if (mPlatformBundle.recordingHost) mPlatformBundle.recordingHost->prepareForDisable();
        unbindEditorCallbacks();
        detachEditorRuntime();
        ports::logError("Playback cannot enable because its required runtime hooks are unavailable");
        return false;
    }
    platform::windows::editor::installWindowsReplayUIBindings();
    attachEditorRuntime();
    // Creating a probe DXGI factory is invalid while load() holds the loader lock.
    if (!editor::hookReplayUI(true)) {
        unbindEditorCallbacks();
        mEditorRuntime.detach(false);
        mReplaySessionAdapter.reset();
        ports::logError("Replay UI hooks are unavailable; replay support will continue without them");
    }
    return true;
}

bool WindowsPlaybackApp::disable() {
    if (auto* bridge = replay::tryActiveReplayHookBridge();
        bridge && (bridge->isIsolatingReplayWorld() || bridge->isReplayWorldCleanupPending())) {
        bridge->stop();
        ports::logError("Playback cannot disable until the replay world has finished closing and been removed");
        return false;
    }

    exporting::applyExportEcoMode(false);
    if (!unhook()) {
        ports::logError("Playback cannot disable because its runtime hooks could not be removed safely");
        return false;
    }

    // Reverse-order teardown: UI hooks and editor runtime were detached in unhook().
    // Keep mPlatformBundle owned until ~WindowsPlaybackApp() so a subsequent disable() -> enable() cycle
    // can cleanly re-register the ports without recreating them.
    unregisterPlatformPorts(mPlatformBundle);
    mActiveRuntime = false;
    mShutDown      = true;
    return true;
}

} // namespace playback::platform::windows::app
