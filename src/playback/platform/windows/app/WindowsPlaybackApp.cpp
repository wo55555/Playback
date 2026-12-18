// clang-format off
// D3D12Compat must set its guards before WindowsPlaybackApp.h pulls in LeviLamina.
#include "playback/platform/windows/render/D3D12Hooks.h"

#include "playback/platform/windows/app/WindowsPlaybackApp.h"
// clang-format on

#include "playback/app/PlaybackUiHost.h"
#include "playback/audio/AudioHooks.h"
#include "playback/audio/ExportAudioCapture.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/configuration/ConfigStore.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/i18n/I18n.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/SeekFreezeHooks.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportEcoMode.h"
#include "playback/exporting/FrameWorkerPool.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/platform/windows/WindowsPlatformHost.h"
#include "playback/platform/windows/WindowsWaveOutAudioOutput.h"
#include "playback/platform/windows/audio/MemorySoundHooks.h"
#include "playback/platform/windows/editor/ReplayUI.h"
#include "playback/platform/windows/editor/WindowsReplayUI.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/sym/GameSymbols.h"
#include "playback/platform/windows/hooks/GuiScaleHooks.h"
#include "playback/platform/windows/hooks/IdleDetectionHooks.h"
#include "playback/platform/windows/hooks/WindowsHookTeardown.h"
#include "playback/platform/windows/mc/WindowsProviderBindings.h"
#include "playback/platform/windows/recording/WindowsRecordingHost.h"
#include "playback/platform/windows/render/WindowsReplayMouseHook.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"
#include "playback/platform/windows/replay/WindowsReplayHost.h"
#include "playback/platform/windows/runtime/ClientTickHooks.h"
#include "playback/platform/windows/runtime/command/Command.h"
#include "playback/platform/windows/screen/MainMenuHooks.h"
#include "playback/platform/windows/visuals/ReplayAttachableHooks.h"
#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"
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

struct HookTeardown {
    bool ok{true};

    void check(bool removed, std::string_view name) {
        if (removed) return;
        ok = false;
        ports::logError("Unable to remove {}; teardown must be retried", name);
    }
};

// Join workers after editor teardown while platform ports are still registered, outside DLL detach.
void shutdownWorkers() {
    audio::external::shutdownPreview();
    audio::external::shutdownAudioCache();
    exporting::shutdownSharedFrameWorkerPool();
    exporting::shutdownEncoderDetection();
}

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
  mPlatformBundle(std::move(platformBundle)),
  mUnifiedHost(game::activeContext()) {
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
        if (auto* waveOut = dynamic_cast<WindowsWaveOutAudioOutput*>(mPlatformBundle.pcmAudioOutput.get())) {
            waveOut->abandonForAbruptExit();
        }
        mUnifiedHost.releaseForAbruptExit();
        mEditorRuntime.releaseForAbruptExit();
        (void)mPlatformBundle.recordingHost.release();
        (void)mReplaySessionAdapter.release();
    } else {
        detachEditorRuntime();
        mPlatformBundle.recordingHost.reset();
        if (mPlatformBundle.gameAudioGainStage && !mPlatformBundle.gameAudioGainStage->reset()) {
            ports::logWarn("Unable to reset game audio gain");
        }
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
    if (mActiveRuntime) {
        ports::logError("Cannot install runtime hooks while teardown is pending");
        return false;
    }

    auto* recordingHost = mPlatformBundle.recordingHost.get();
    auto  rollback      = [&](bool networkAttempted, bool tickAttempted) {
        HookTeardown cleanup;
        if (tickAttempted) cleanup.check(runtime::hookClientTick(false), "client tick hooks");
        if (networkAttempted && recordingHost) cleanup.check(recordingHost->hookNetwork(false), "network hooks");
        cleanup.check(exporting::hookIdleDetection(false), "idle detection guard");
        cleanup.check(screen::hookMainMenu(false), "main menu hooks");
        mActiveRuntime = !cleanup.ok;
    };
    if (!screen::hookMainMenu(true)) {
        ports::logError("Unable to install required main menu hooks");
        rollback(false, false);
        return false;
    }
    if (!exporting::hookIdleDetection(true)) {
        ports::logWarn("Unable to install the idle detection guard; video export is disabled");
    }
    ports::logDebug("Offline render hooks deferred until video export starts");
    if (recordingHost && !recordingHost->hookNetwork(true)) {
        rollback(true, false);
        return false;
    }
    if (!runtime::hookClientTick(true)) {
        rollback(true, true);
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
    // Picker callbacks can still touch the editor and registered ports until the worker drains.
    if (auto* host = dynamic_cast<WindowsPlatformHost*>(mPlatformBundle.host.get())) host->shutdown();
    if (!mActiveRuntime) return true;

    // A partial teardown is neither installed nor safe to unload. Keep the runtime and ports alive for retry.
    mRuntimeInstalled = false;
    auto stopStatus   = mUnifiedHost.stop();
    if (auto const* error = game::errorOf(stopStatus)) {
        ports::logError(
            "Unified host stop failed at {}: {}; teardown must be retried",
            error->primitive,
            error->reason
        );
        return false;
    }
    HookTeardown cleanup;
    cleanup.check(exporting::hookGuiScale(false), "GUI scale hook");
    cleanup.check(editor::graphics::hookCameraRender(false), "camera render hooks");
    cleanup.check(runtime::hookClientTick(false), "client tick hooks");
    auto* recordingHost = mPlatformBundle.recordingHost.get();
    if (recordingHost) cleanup.check(recordingHost->hookNetwork(false), "network hooks");
    if (editor::isReplayUiHooked()) {
        cleanup.check(editor::hookReplayUI(false), "replay UI hooks");
    } else {
        // Early load, partial UI installation, or retry: hookReplayUI drops its binding before removing hooks.
        cleanup.check(editor::graphics::hookRendererInit(false), "renderer initialization hooks");
        cleanup.check(editor::graphics::hookD3D12(false), "replay overlay hooks");
        cleanup.check(editor::graphics::hookReplayMouse(false), "replay input hooks");
    }
    cleanup.check(exporting::hookOfflineRenderClock(false), "offline render clock hooks");
    cleanup.check(tryUnhookOfflineRenderTime(), "offline render time hooks");
    // The replay session installs these for its whole lifetime; release them with the mod.
    cleanup.check(tryUnhookReplayFirstPersonHands(), "first-person hand hooks");
    cleanup.check(tryUnhookReplayAttachables(), "attachable hooks");
    cleanup.check(visuals::hookReplaySubjectHide(false, visuals::SubjectHideReason::Session), "subject hide hooks");
    cleanup.check(visuals::tryUnhookReplayContainerKeepOpen(), "container keep-open hook");
    cleanup.check(tryUnhookReplayHud(), "replay HUD hooks");
    cleanup.check(exporting::hookIdleDetection(false), "idle detection guard");
    cleanup.check(screen::hookMainMenu(false), "main menu hooks");
    cleanup.check(editor::graphics::hookSeekFreeze(false), "seek freeze hook");
    visuals::setReplaySolidSkySupportProbe(nullptr);
    cleanup.check(visuals::hookReplayWorldEnv(false), "world environment hooks");
    cleanup.check(tryUnhookReplayHudVisibility(), "HUD visibility hooks");
    cleanup.check(tryUnhookRecordControls(), "record controls hooks");
    cleanup.check(audio::hookMemorySounds(false), "memory sound hooks");
    if (mPlatformBundle.gameAudioGainStage) {
        cleanup.check(mPlatformBundle.gameAudioGainStage->reset(), "game audio gain stage");
    }
    cleanup.check(audio::exportcap::uninstall() && !audio::exportcap::hasRetainedState(), "export audio capture");
    if (cleanup.ok) cleanup.check(tryUnhookWindowsAudioHooks(), "Windows audio hooks");
    if (!cleanup.ok) return false;

    mEventListeners.clear();
    unbindEditorCallbacks();
    platform::windows::editor::resetWindowsReplayUIBindings();
    if (mReplaySessionAdapter) mReplaySessionAdapter->resetExport();
    if (auto* replayHost = dynamic_cast<windows::replay::WindowsReplayHost*>(mReplaySessionAdapter.get())) {
        replayHost->shutdown();
    }
    if (recordingHost) recordingHost->prepareForDisable();
    detachEditorRuntime();
    shutdownWorkers();
    if (mPlatformBundle.pcmAudioOutput) {
        mPlatformBundle.pcmAudioOutput->close();
    }
    mLevelId.clear();
    mMode.store(PlaybackMode::Unknown);
    mCameraRenderInstalled = false;
    mGuiScaleInstalled     = false;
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
            mActiveRuntime = true;
            ports::logError("Unable to roll back the early D3D12 renderer hook after runtime hook failure");
        } else {
            platform::windows::editor::resetWindowsReplayUIBindings();
        }
        ports::logError("Playback cannot load because its required runtime hooks are unavailable");
        return false;
    }
    return true;
}

bool WindowsPlaybackApp::startUnifiedHost() {
    auto* host = dynamic_cast<recording::WindowsRecordingHost*>(mPlatformBundle.recordingHost.get());
    if (!host) {
        ports::logError("Windows recording host is unavailable");
        return false;
    }
    if (!mReplaySessionAdapter && mPlatformBundle.createReplaySession) {
        mReplaySessionAdapter = mPlatformBundle.createReplaySession();
    }
    auto* replayHost = dynamic_cast<windows::replay::WindowsReplayHost*>(mReplaySessionAdapter.get());
    if (!replayHost) {
        ports::logError("Windows replay host is unavailable");
        return false;
    }
    host->attachForEnable([this] { return isReplayMode(); });
    auto& engine = host->engine();
    engine.openIngress();
    ::playback::app::LifecycleCallbacks callbacks{};
    callbacks.ingress = engine.makeIngressCallbacks();
    callbacks.ingress.onClientTick =
        [replayHost, tick = std::move(callbacks.ingress.onClientTick)](game::TickSample const& sample) {
            tick(sample);
            replayHost->onClientTick(sample);
        };
    callbacks.ingress.onClientUpdate = [host, replayHost](game::ClientUpdateSample const& sample) {
        host->drainRuntimeTasks();
        replayHost->onClientUpdate(sample);
    };
    callbacks.ingress.onSessionChanged = [&engine, replayHost, changed = std::move(callbacks.ingress.onSessionChanged)](
                                             game::SessionState const& session
                                         ) {
        changed(session);
        replayHost->onSessionChanged(session);
        if (session.inWorld) engine.syncPassiveCapture(true, engine.isReplayMode());
    };
    callbacks.onStopRecording = [&engine] {
        engine.onWorldExited();
        engine.syncPassiveCapture(false, false);
        engine.closeIngress();
        engine.waitForExport();
    };
    callbacks.onStopReplay  = [replayHost] { replayHost->stopForDisable(); };
    callbacks.onJoinWorkers = [host] {
        host->drainRuntimeTasks();
        host->engine().releaseWorkerPool();
    };
    auto startStatus = mUnifiedHost.start(std::move(callbacks));
    if (auto const* error = game::errorOf(startStatus)) {
        ports::logError("Unified host start failed at {}: {}", error->primitive, error->reason);
        engine.closeIngress();
        replayHost->stopForDisable();
        return false;
    }
    // Re-enabling inside a world does not produce a second join event.
    auto const session = mUnifiedHost.sessionState();
    if (session.inWorld) {
        refreshMode();
        mc::dispatchSessionChanged(game::activeContext(), session);
    }
    return true;
}

bool WindowsPlaybackApp::enable() {
    if (mUnifiedHost.isRunning()) return mRuntimeInstalled;
    mShutDown = false;
    registerPlatformPorts(mPlatformBundle);
    audio::external::startupAudioCache();
    audio::external::startupPreview();
    ports::logDebug("Recording replays for Minecraft {}", core::format::PlaybackMeta::currentGameVersion());
    logStartupDiagnostics();
    if (!hook()) {
        ports::logError("Playback cannot enable because its required runtime hooks are unavailable");
        if (mActiveRuntime) return false;
        if (auto* vm = mEditorRuntime.recordingViewModel()) {
            vm->setSession(nullptr);
        }
        unbindEditorCallbacks();
        detachEditorRuntime();
        shutdownWorkers();
        return false;
    }
    if (!startUnifiedHost()) {
        if (!unhook()) ports::logError("Unified host startup rollback requires another teardown attempt");
        return false;
    }
    if (auto* host = dynamic_cast<WindowsPlatformHost*>(mPlatformBundle.host.get())) host->startup();
    platform::windows::editor::installWindowsReplayUIBindings();
    attachEditorRuntime();
    // Creating a probe DXGI factory is invalid while load() holds the loader lock.
    if (!editor::hookReplayUI(true)) {
        unbindEditorCallbacks();
        mEditorRuntime.detach(false);
        // Unified ingress still owns callbacks targeting the replay host until stop succeeds.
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
    shutdownWorkers();
    if (mPlatformBundle.pcmAudioOutput) {
        mPlatformBundle.pcmAudioOutput->close();
    }
    unregisterPlatformPorts(mPlatformBundle);
    mActiveRuntime = false;
    mShutDown      = true;
    return true;
}

} // namespace playback::platform::windows::app
