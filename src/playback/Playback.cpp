#include "Playback.h"

#include "playback/Playback.h"
#include "playback/action/Action.h"
#include "playback/audio/AudioHooks.h"
#include "playback/audio/ExportAudioCapture.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/audio/MemorySoundHooks.h"
#include "playback/configuration/Config.h"
#include "playback/editor/ReplayUI.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/SeekFreezeHooks.h"
#include "playback/editor/ui/ReplayEditor.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportEcoMode.h"
#include "playback/exporting/GuiScaleHooks.h"
#include "playback/exporting/IdleDetectionHooks.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/exporting/OfflineRenderTimeHooks.h"
#include "playback/record/ChunkMutationBarrier.h"
#include "playback/record/Recorder.h"
#include "playback/replay/ReplaySession.h"
#include "playback/runtime/ClientTickHooks.h"
#include "playback/runtime/command/Command.h"
#include "playback/screen/MainMenuHooks.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/visuals/ReplayAttachableHooks.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/visuals/ReplayHudHooks.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplaySubjectHideHooks.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include "ll/api/event/EventBus.h"
#include "ll/api/event/ListenerBase.h"
#include "ll/api/event/client/ClientCancelJoinLevelEvent.h"
#include "ll/api/event/client/ClientExitLevelEvent.h"
#include "ll/api/event/client/ClientJoinLevelEvent.h"
#include "ll/api/event/client/ClientStartJoinLevelEvent.h"
#include "ll/api/event/command/ClientCommandRegisterEvent.h"
#include "ll/api/i18n/I18n.h"
#include "ll/api/io/LogLevel.h"
#include "ll/api/io/Logger.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/service/Bedrock.h"

#include "mc/client/multiplayer/ClientLevel.h"
#include "mc/world/level/Level.h"

#include <atomic>
#include <memory>
#include <string>

namespace playback {

struct Playback::Impl {
    configuration::Config            mConfig;
    std::set<ll::event::ListenerPtr> mEventListeners;
    std::atomic<PlaybackMode>        mMode{PlaybackMode::Unknown};
    std::string                      mLevelId;
    bool                             mCameraRenderInstalled{};
    bool                             mGuiScaleInstalled{};
    bool                             mRuntimeInstalled{};
};

Playback::Playback() : impl(std::make_unique<Impl>()), mSelf(*ll::mod::NativeMod::current()) {}
Playback::~Playback() = default;

Playback& Playback::getInstance() {
    static Playback instance;
    return instance;
}

configuration::Config& Playback::getConfig() { return impl->mConfig; }

std::set<ll::event::ListenerPtr>& Playback::getEventListeners() { return impl->mEventListeners; }

void Playback::setupCommands() {
    auto& commandConfig = this->getConfig().command;

    runtime::command::registerPlaybackCommand();
    runtime::command::registerRecordCommand(commandConfig.record);
}

void Playback::registerActions() {
    auto& registry = action::ActionRegistry::getInstance();

    registry.registerAction(std::make_unique<action::ActionNextTick>());
    registry.registerAction(std::make_unique<action::ActionSnapshotContext>());
    registry.registerAction(std::make_unique<action::ActionCreateLocalPlayer>());
    registry.registerAction(std::make_unique<action::ActionLevelChunkCached>());
    registry.registerAction(std::make_unique<action::ActionSubChunkCached>());
    registry.registerAction(std::make_unique<action::ActionConfigurationPacket>());
    registry.registerAction(std::make_unique<action::ActionGamePacket>());
    registry.registerAction(std::make_unique<action::ActionMoveEntities>());
    registry.registerAction(std::make_unique<action::ActionLocalCameraOffset>());
    registry.registerAction(std::make_unique<action::ActionLocalViewSamples>());
    registry.registerAction(std::make_unique<action::ActionMemorySound>());
    registry.registerAction(std::make_unique<action::ActionModChannelDict>());
    registry.registerAction(std::make_unique<action::ActionModStateBaseline>());
    registry.registerAction(std::make_unique<action::ActionModData>());
}

bool Playback::hook() {
    if (impl->mRuntimeInstalled) return true;

    screen::hookMainMenu(true);
    if (!exporting::hookIdleDetection(true)) {
        getSelf().getLogger().warn("Unable to install the idle detection guard; video export is disabled");
    }
    getSelf().getLogger().debug("Offline render hooks deferred until video export starts");
    if (!record::hookNetwork(true)) {
        (void)exporting::hookIdleDetection(false);
        screen::hookMainMenu(false);
        return false;
    }
    if (!runtime::hookClientTick(true)) {
        if (!record::hookNetwork(false)) {
            getSelf().getLogger().error("Unable to roll back replay network hooks after client tick hook failure");
        }
        (void)exporting::hookIdleDetection(false);
        screen::hookMainMenu(false);
        return false;
    }
    impl->mCameraRenderInstalled = editor::graphics::hookCameraRender(true);
    if (!impl->mCameraRenderInstalled) {
        getSelf().getLogger().warn("Unable to install camera render hooks; camera timelines are disabled");
    }
    impl->mGuiScaleInstalled = exporting::hookGuiScale(true);
    if (!impl->mGuiScaleInstalled) {
        getSelf().getLogger().warn(
            "Unable to install the GUI scale override; exports will leave the UI scale to the game"
        );
    }
    if (!editor::graphics::hookSeekFreeze(true)) {
        getSelf().getLogger().warn("Unable to install the seek freeze hook; seeks will show catch-up frames");
    }
    audio::external::setFfmpegSearchDirectory(getSelf().getModDir());
    if (audio::hooks::install()) {
        (void)audio::exportcap::install();
    }
    if (!audio::hookMemorySounds(true)) {
        getSelf().getLogger().warn("Unable to install memory sound hook; in-memory audio clips will not be recorded");
    }
    screen::hookRecordControls(true);
    visuals::hookReplayHudVisibility(true);
    visuals::hookReplayEntityVisibility(true);
    if (!visuals::hookReplayWorldEnv(true)) {
        getSelf().getLogger().warn("Unable to install replay world environment hooks");
    }

    getEventListeners().emplace(
        ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientCommandRegisterEvent>([this](auto&&) {
            setupCommands();
        })
    );
    getEventListeners().emplace(
        ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientStartJoinLevelEvent>([this](auto&&) {
            replay::ReplaySession::getInstance().onLevelStartJoin();
            record::ChunkMutationBarrier::setActiveLevel(nullptr);
            impl->mLevelId.clear();
            impl->mMode.store(PlaybackMode::Unknown);
        })
    );
    getEventListeners().emplace(
        ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientCancelJoinLevelEvent>([](auto&&) {
            replay::ReplaySession::getInstance().onLevelJoinCancelled();
        })
    );
    getEventListeners().emplace(
        ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientJoinLevelEvent>(
            [this](ll::event::ClientJoinLevelEvent& event) {
                record::ChunkMutationBarrier::setActiveLevel(event.player().getLevel().asClientLevel());
                replay::ReplaySession::getInstance().onLevelJoined(event.player());
                refreshMode(event.player().getLevel());
            }
        )
    );
    getEventListeners().emplace(
        ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientExitLevelEvent>([this](auto&&) {
            auto& replaySession = replay::ReplaySession::getInstance();
            replaySession.onLevelExit();
            auto& recorder = record::Recorder::getInstance();
            if (recorder.isActive()) recorder.stop();
            record::ChunkMutationBarrier::setActiveLevel(nullptr);
            impl->mLevelId.clear();
            impl->mMode.store(PlaybackMode::Unknown);
        })
    );
    impl->mRuntimeInstalled = true;
    return true;
}

bool Playback::unhook() {
    if (!impl->mRuntimeInstalled) return true;
    if (impl->mGuiScaleInstalled && !exporting::hookGuiScale(false)) return false;
    if (impl->mCameraRenderInstalled && !editor::graphics::hookCameraRender(false)) return false;
    if (!runtime::hookClientTick(false)) {
        if (impl->mCameraRenderInstalled) (void)editor::graphics::hookCameraRender(true);
        return false;
    }
    if (!record::hookNetwork(false)) {
        bool tickRestored   = runtime::hookClientTick(true);
        bool cameraRestored = !impl->mCameraRenderInstalled || editor::graphics::hookCameraRender(true);
        getSelf().getLogger().error(
            "Unable to remove replay network hooks; client tick hook restoration={}, camera hook restoration={}",
            tickRestored,
            cameraRestored
        );
        return false;
    }
    if (!editor::hookReplayUI(false)) {
        bool uiRestored      = editor::hookReplayUI(true);
        bool networkRestored = record::hookNetwork(true);
        bool tickRestored    = runtime::hookClientTick(true);
        bool cameraRestored  = !impl->mCameraRenderInstalled || editor::graphics::hookCameraRender(true);
        getSelf().getLogger().error(
            "Unable to remove replay UI hooks (ui restoration={}, network restoration={}, "
            "client tick restoration={}, camera hook restoration={})",
            uiRestored,
            networkRestored,
            tickRestored,
            cameraRestored
        );
        return false;
    }
    if (!exporting::hookOfflineRenderClock(false)) {
        getSelf().getLogger().error("Unable to remove export-scoped offline render hooks during shutdown");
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
        bool uiRestored      = editor::hookReplayUI(true);
        bool networkRestored = record::hookNetwork(true);
        bool tickRestored    = runtime::hookClientTick(true);
        bool cameraRestored  = !impl->mCameraRenderInstalled || editor::graphics::hookCameraRender(true);
        getSelf().getLogger().error(
            "Unable to remove the idle detection guard (UI restoration={}, network restoration={}, client tick "
            "restoration={}, camera hook restoration={})",
            uiRestored,
            networkRestored,
            tickRestored,
            cameraRestored
        );
        return false;
    }

    exporting::stopEncoderDetection();
    audio::external::shutdownPreview();
    audio::external::shutdownAudioCache();
    (void)audio::hookMemorySounds(false);
    audio::exportcap::uninstall();
    audio::hooks::uninstall();
    if (!editor::graphics::hookSeekFreeze(false)) {
        getSelf().getLogger().warn("Unable to remove the seek freeze hook during shutdown");
    }
    visuals::hookReplayWorldEnv(false);
    visuals::hookReplayEntityVisibility(false);
    visuals::hookReplayHudVisibility(false);
    screen::hookRecordControls(false);
    screen::hookMainMenu(false);
    getEventListeners().clear();
    impl->mLevelId.clear();
    impl->mMode.store(PlaybackMode::Unknown);
    impl->mCameraRenderInstalled = false;
    impl->mGuiScaleInstalled     = false;
    impl->mRuntimeInstalled      = false;
    return true;
}

bool Playback::refreshMode() {
    auto level = ll::service::getMultiPlayerLevel();
    if (!level) {
        if (impl->mMode.load() != PlaybackMode::Unknown) {
            impl->mLevelId.clear();
            impl->mMode.store(PlaybackMode::Unknown);
        }
        return false;
    }

    refreshMode(level.value());
    return impl->mMode.load() != PlaybackMode::Unknown;
}

void Playback::refreshMode(Level& level) {
    auto const& levelId = level.getLevelId();
    if (levelId.empty()) return;

    auto mode = replay::ReplaySession::isReplayLevel(level) ? PlaybackMode::Replay : PlaybackMode::Record;

    if (impl->mLevelId != levelId) {
        impl->mLevelId = levelId;
    }

    impl->mMode.store(mode);
}

PlaybackMode Playback::getMode() const { return impl->mMode.load(); }

bool Playback::isReplayMode() const { return impl->mMode.load() == PlaybackMode::Replay; }

void configurationLog() {
#ifdef DEBUG
    auto& logger = Playback::getInstance().getSelf().getLogger();
    logger.setLevel(ll::io::LogLevel::Debug);
#endif
}

bool Playback::load() {
    configurationLog();
    editor::ui::loadIgnoredCustomPacketsPreference();

    const auto& logger = getSelf().getLogger();

    if (auto result = ll::i18n::getInstance().load(getSelf().getLangDir()); !result) {
        logger.error("Failed to load I18n");
        result.error().log(getSelf().getLogger());
    }

    registerActions();
    if (!editor::hookReplayUIRendererInit(true)) {
        logger.error("Unable to install the early D3D12 renderer hook; the replay timeline may be unavailable");
    }
    if (!hook()) {
        if (!editor::hookReplayUIRendererInit(false)) {
            logger.error("Unable to roll back the early D3D12 renderer hook after runtime hook failure");
        }
        logger.error("Playback cannot load because its required network hooks are unavailable");
        return false;
    }
    return true;
}

bool Playback::enable() {
    const auto& logger = getSelf().getLogger();

    logger.debug("Recording replays for Minecraft {}", record::PlaybackMeta::currentGameVersion());
    if (!hook()) {
        logger.error("Playback cannot enable because its required runtime hooks are unavailable");
        return false;
    }
    // Creating a probe DXGI factory is invalid while load() holds the loader lock.
    if (!editor::hookReplayUI(true)) {
        logger.error("Replay UI hooks are unavailable; replay support will continue without them");
    }
    return true;
}

bool Playback::disable() {
    const auto& logger = getSelf().getLogger();

    auto& replaySession = replay::ReplaySession::getInstance();
    if (replaySession.isIsolatingReplayWorld() || replaySession.isReplayWorldCleanupPending()) {
        replaySession.stop();
        logger.error("Playback cannot disable until the replay world has finished closing and been removed");
        return false;
    }

    exporting::applyExportEcoMode(false);
    record::Recorder::getInstance().stop();
    record::Recorder::getInstance().waitForExport();
    record::Recorder::getInstance().releaseWorkerPool();
    if (!unhook()) {
        logger.error("Playback cannot disable because its runtime hooks could not be removed safely");
        return false;
    }
    return true;
}

} // namespace playback

LL_REGISTER_MOD(playback::Playback, playback::Playback::getInstance());
