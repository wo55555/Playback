#include "playback/app/PlaybackApp.h"

#include "playback/app/PlaybackUiHost.h"
#include "playback/audio/AudioHooks.h"
#include "playback/audio/ExportAudioCapture.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/audio/MemorySoundHooks.h"
#include "playback/configuration/ConfigStore.h"
#include "playback/core/i18n/I18n.h"
#include "playback/editor/ReplayUI.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/SeekFreezeHooks.h"
#include "playback/exporting/ExportEcoMode.h"
#include "playback/exporting/GuiScaleHooks.h"
#include "playback/exporting/IdleDetectionHooks.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/exporting/OfflineRenderTimeHooks.h"
#include "playback/game/Services.h"
#include "playback/game/compat/ClientLevelCompat.h"
#include "playback/game/sym/GameSymbols.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/AudioFileDecoder.h"
#include "playback/ports/GameAudioGainStage.h"
#include "playback/ports/IPreferencesStore.h"
#include "playback/ports/IRecordingSession.h"
#include "playback/ports/IReplaySession.h"
#include "playback/ports/ImageCodec.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PcmAudioOutput.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ProcessIdentity.h"
#include "playback/ports/ScopedPortRegistration.h"
#include "playback/ports/ZipArchive.h"
#include "playback/profiles/TargetProfile.h"
#include "playback/record/ChunkMutationBarrier.h"
#include "playback/record/Recorder.h"
#include "playback/replay/WindowsReplayHookBridge.h"
#include "playback/runtime/ClientTickHooks.h"
#include "playback/runtime/command/Command.h"
#include "playback/screen/MainMenuHooks.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/state/recording/RecordingViewModel.h"
#include "playback/visuals/ReplayAttachableHooks.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/visuals/ReplayHudHooks.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplaySubjectHideHooks.h"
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

namespace playback::app {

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

class WindowsRecordingSession final : public ports::IRecordingSession {
public:
    [[nodiscard]] bool isReplayMode() const override { return Playback::getInstance().isReplayMode(); }

    [[nodiscard]] bool isActive() const override { return record::Recorder::getInstance().isActive(); }

    [[nodiscard]] bool hasPendingRecording() const override {
        return record::Recorder::getInstance().hasPendingRecording();
    }

    [[nodiscard]] std::string pendingRecordingName() const override {
        return record::Recorder::getInstance().pendingRecordingName();
    }

    bool savePendingRecording(std::string_view name) override {
        return record::Recorder::getInstance().savePendingRecording(name);
    }

    void discard() override { record::Recorder::getInstance().discard(); }

    void discardPendingRecording() override { record::Recorder::getInstance().discardPendingRecording(); }
};

} // namespace

PlaybackApp::PlaybackApp(Playback& owner, platform::PlatformBundle platformBundle)
: mOwner(owner),
  mPlatformBundle(std::move(platformBundle)) {
    registerPlatformPorts(mPlatformBundle);
}

PlaybackApp::~PlaybackApp() {
    if (mShutDown) return;

    visuals::setReplaySolidSkySupportProbe(nullptr);

    editor::bindEditorApp(nullptr, nullptr, nullptr, nullptr, nullptr);

    // CRITICAL Windows exit-safety:
    // During normal disable()/unhook(), mEditorRuntime is explicitly detached before mPlatformBundle ports are
    // unregistered. If ~PlaybackApp() runs during abrupt process exit without disable() (for example on window close /
    // ExitProcess), the OS may have already killed worker threads and destroyed statics in other translation units.
    // Calling ~EditorController() on a potentially live export or session in that state can deadlock or touch dead
    // statics, so releaseForAbruptExit() intentionally preserves the exit-safety guarantee when mActiveRuntime is still
    // true.
    if (mActiveRuntime) {
        mEditorRuntime.releaseForAbruptExit();
        (void)mRecordingSession.release();
        (void)mReplaySessionAdapter.release();
    } else {
        mEditorRuntime.detach(false);
        mRecordingSession.reset();
        mReplaySessionAdapter.reset();
        audio::external::shutdownPreview();
        audio::external::shutdownAudioCache();
    }

    unregisterPlatformPorts(mPlatformBundle);
}

configuration::Config& PlaybackApp::config() { return mConfig; }

std::set<ll::event::ListenerPtr>& PlaybackApp::eventListeners() { return mEventListeners; }

void PlaybackApp::setupCommands() {
    auto& commandConfig = mConfig.command;

    runtime::command::registerPlaybackCommand();
    runtime::command::registerRecordCommand(commandConfig.record);
}

bool PlaybackApp::hook() {
    if (mRuntimeInstalled) return true;

    screen::hookMainMenu(true);
    if (!exporting::hookIdleDetection(true)) {
        ports::logWarn("Unable to install the idle detection guard; video export is disabled");
    }
    ports::logDebug("Offline render hooks deferred until video export starts");
    if (!record::hookNetwork(true)) {
        (void)exporting::hookIdleDetection(false);
        screen::hookMainMenu(false);
        return false;
    }
    if (!runtime::hookClientTick(true)) {
        if (!record::hookNetwork(false)) {
            ports::logError("Unable to roll back replay network hooks after client tick hook failure");
        }
        (void)exporting::hookIdleDetection(false);
        screen::hookMainMenu(false);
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
    if (audio::hooks::install()) {
        (void)audio::exportcap::install();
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
            record::ChunkMutationBarrier::setActiveLevel(nullptr);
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
                record::ChunkMutationBarrier::setActiveLevel(game::compat::asClientLevel(event.player().getLevel()));
                if (auto* bridge = replay::tryActiveReplayHookBridge()) {
                    bridge->onLevelJoined(event.player());
                }
                refreshMode(event.player().getLevel());
            }
        )
    );
    mEventListeners.emplace(
        ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientExitLevelEvent>([this](auto&&) {
            if (auto* bridge = replay::tryActiveReplayHookBridge()) {
                bridge->onLevelExit();
            }
            auto& recorder = record::Recorder::getInstance();
            if (recorder.isActive() || recorder.hasPendingRecording()) recorder.stop();
            record::ChunkMutationBarrier::setActiveLevel(nullptr);
            mLevelId.clear();
            mMode.store(PlaybackMode::Unknown);
        })
    );
    mRuntimeInstalled = true;
    mActiveRuntime    = true;
    return true;
}

bool PlaybackApp::unhook() {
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
    if (!record::hookNetwork(false)) {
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
        bool networkRestored  = record::hookNetwork(true);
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
        bool networkRestored  = record::hookNetwork(true);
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
    if (!exporting::hookIdleDetection(false)) {
        bool uiRestored       = editor::hookReplayUI(true);
        bool networkRestored  = record::hookNetwork(true);
        bool tickRestored     = runtime::hookClientTick(true);
        bool cameraRestored   = !mCameraRenderInstalled || editor::graphics::hookCameraRender(true);
        bool guiScaleRestored = !mGuiScaleInstalled || exporting::hookGuiScale(true);
        ports::logError(
            "Unable to remove the idle detection guard (UI restoration={}, network restoration={}, client tick "
            "restoration={}, camera hook restoration={}, GUI scale restoration={})",
            uiRestored,
            networkRestored,
            tickRestored,
            cameraRestored,
            guiScaleRestored
        );
        return false;
    }

    audio::external::shutdownPreview();
    audio::external::shutdownAudioCache();
    (void)audio::hookMemorySounds(false);
    audio::exportcap::uninstall();
    audio::hooks::uninstall();
    if (!editor::graphics::hookSeekFreeze(false)) {
        ports::logWarn("Unable to remove the seek freeze hook during shutdown");
    }
    visuals::setReplaySolidSkySupportProbe(nullptr);
    visuals::hookReplayWorldEnv(false);
    visuals::hookReplayHudVisibility(false);
    screen::hookRecordControls(false);
    screen::hookMainMenu(false);
    mEventListeners.clear();
    mLevelId.clear();
    mMode.store(PlaybackMode::Unknown);
    mCameraRenderInstalled = false;
    mGuiScaleInstalled     = false;
    mRuntimeInstalled      = false;
    detachEditorRuntime();
    mActiveRuntime = false;
    return true;
}

bool PlaybackApp::refreshMode() {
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

void PlaybackApp::refreshMode(Level& level) {
    auto const& levelId = level.getLevelId();
    if (levelId.empty()) return;

    auto mode = replay::isReplayLevel(level) ? PlaybackMode::Replay : PlaybackMode::Record;

    if (mLevelId != levelId) {
        mLevelId = levelId;
    }

    mMode.store(mode);
}

PlaybackMode PlaybackApp::mode() const { return mMode.load(); }

bool PlaybackApp::isReplayMode() const { return mMode.load() == PlaybackMode::Replay; }

void PlaybackApp::attachEditorRuntime() {
    if (!mReplaySessionAdapter && mPlatformBundle.createReplaySession) {
        mReplaySessionAdapter = mPlatformBundle.createReplaySession();
    }
    if (!mRecordingSession) {
        mRecordingSession = std::make_unique<WindowsRecordingSession>();
    }
    if (mReplaySessionAdapter) {
        mEditorRuntime.attach(
            *mReplaySessionAdapter,
            mRecordingSession.get(),
            PlaybackUiHost::makeDefaultRuntimeCallbacks(),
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

void PlaybackApp::detachEditorRuntime() {
    editor::bindEditorApp(nullptr, nullptr, nullptr, nullptr, nullptr);
    mEditorRuntime.detach(false);
    mRecordingSession.reset();
    // Destroy session adapter after mEditorRuntime.detach() because EditorController holds a reference to it.
    mReplaySessionAdapter.reset();
}

void PlaybackApp::logStartupDiagnostics() {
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

bool PlaybackApp::load() {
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

    if (!editor::hookReplayUIRendererInit(true)) {
        ports::logError("Unable to install the early D3D12 renderer hook; the replay timeline may be unavailable");
    }
    if (!hook()) {
        if (!editor::hookReplayUIRendererInit(false)) {
            ports::logError("Unable to roll back the early D3D12 renderer hook after runtime hook failure");
        }
        ports::logError("Playback cannot load because its required network hooks are unavailable");
        return false;
    }
    return true;
}

bool PlaybackApp::enable() {
    mShutDown = false;
    registerPlatformPorts(mPlatformBundle);
    ports::logDebug("Recording replays for Minecraft {}", record::PlaybackMeta::currentGameVersion());
    logStartupDiagnostics();
    if (!hook()) {
        if (auto* vm = mEditorRuntime.recordingViewModel()) {
            vm->setSession(nullptr);
        }
        ports::logError("Playback cannot enable because its required runtime hooks are unavailable");
        return false;
    }
    attachEditorRuntime();
    // Creating a probe DXGI factory is invalid while load() holds the loader lock.
    if (!editor::hookReplayUI(true)) {
        detachEditorRuntime();
        mActiveRuntime = false;
        ports::logError("Replay UI hooks are unavailable; replay support will continue without them");
    }
    return true;
}

bool PlaybackApp::disable() {
    if (auto* bridge = replay::tryActiveReplayHookBridge();
        bridge && (bridge->isIsolatingReplayWorld() || bridge->isReplayWorldCleanupPending())) {
        bridge->stop();
        ports::logError("Playback cannot disable until the replay world has finished closing and been removed");
        return false;
    }

    exporting::applyExportEcoMode(false);
    record::Recorder::getInstance().stop();
    record::Recorder::getInstance().waitForExport();
    record::Recorder::getInstance().releaseWorkerPool();
    if (!unhook()) {
        ports::logError("Playback cannot disable because its runtime hooks could not be removed safely");
        return false;
    }

    // Reverse-order teardown: UI hooks and editor runtime were detached in unhook().
    // Keep mPlatformBundle owned until ~PlaybackApp() so a subsequent disable() -> enable() cycle
    // can cleanly re-register the ports without recreating them.
    detachEditorRuntime();
    audio::external::shutdownPreview();
    audio::external::shutdownAudioCache();
    unregisterPlatformPorts(mPlatformBundle);
    mActiveRuntime = false;
    mShutDown      = true;
    return true;
}

} // namespace playback::app
