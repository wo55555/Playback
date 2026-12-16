#include "playback/platform/windows/WindowsReplaySessionAdapter.h"

#include "playback/audio/ExportAudioCapture.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/exporting/ExportDriverPlatformPort.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/exporting/OfflineRenderBoundary.h"
#include "playback/exporting/OfflineRenderFrameExecutor.h"
#include "playback/exporting/OfflineRenderPlatformPort.h"
#include "playback/exporting/PngSequenceWriter.h"
#include "playback/exporting/ReplayExportService.h"
#include "playback/keyframe/FirstPersonView.h"
#include "playback/platform/windows/render/ImGuiRenderer.h"
#include "playback/platform/windows/replay/WindowsReplayBackend.h"
#include "playback/ports/IPreferencesStore.h"
#include "playback/ports/PlatformHost.h"
#include "playback/replay/WindowsReplayHookBridge.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include <utility>

namespace playback::platform::windows {

namespace {

[[nodiscard]] exporting::ExportCoordinatorPorts makeExportCoordinatorPorts() {
    exporting::ExportCoordinatorPorts ports;
    ports.makeWriter = [](exporting::ExportFormat format) -> std::unique_ptr<exporting::IFrameWriter> {
        if (format == exporting::ExportFormat::Mp4Video) return std::make_unique<exporting::FfmpegVideoWriter>();
        return std::make_unique<exporting::PngSequenceWriter>();
    };
    ports.isFormatAvailable = [](exporting::ExportFormat) { return exporting::FfmpegVideoWriter::isAvailable(); };
    ports.onFrameAccepted   = [](uint64_t frameIndex, bool hardCut, bool muteAudio) {
        playback::audio::exportcap::onFrameAccepted(frameIndex, hardCut, muteAudio);
    };
    return ports;
}

[[nodiscard]] exporting::ExportKeyframePorts makeExportKeyframePorts(ports::IReplaySession* session) {
    exporting::ExportKeyframePorts ports;
    ports.session                  = session;
    ports.sampleRecordedPlayerView = [](visuals::ReplaySampleTime const& time) {
        return keyframe::sampleRecordedPlayerView(time);
    };
    ports.setSubjectHidden = [](bool hidden) {
        visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Export, hidden);
    };
    ports.setSubjectThirdPerson = [](bool thirdPerson) { visuals::setReplaySubjectThirdPerson(thirdPerson); };
    return ports;
}

[[nodiscard]] exporting::ExportDriverPlatformPort makeExportDriverPlatformPort(replay::WindowsReplayBackend* backend) {
    auto port               = exporting::makeWindowsExportDriverPlatformPort();
    port.makeRenderBoundary = [backend](ports::IReplaySession& replay) {
        auto renderPort = exporting::makeWindowsOfflineRenderPlatformPort(editor::graphics::gImGuiRenderer);
        renderPort.setExportChunkFadeSkip    = visuals::setExportChunkFadeSkip;
        renderPort.snapLoadedRenderChunkFade = [backend] {
            auto* const client = backend->getExportClientInstance();
            auto const  dim    = backend->getObserverDimensionId();
            if (client && dim) visuals::snapLoadedRenderChunkFade(client, *dim);
        };
        renderPort.sampleChunkSettle = [backend]() -> std::optional<exporting::ExportChunkSettleSample> {
            auto* const client = backend->getExportClientInstance();
            auto const  dim    = backend->getObserverDimensionId();
            if (!client || !dim) return std::nullopt;
            auto const snap = visuals::sampleExportRenderChunkSettle(client, *dim);
            return exporting::ExportChunkSettleSample{
                .inFlight                  = snap.inFlight,
                .builtChunks               = snap.builtChunks,
                .chunkQueueSize            = snap.chunkQueueSize,
                .terrainChunkQueueSize     = snap.terrainChunkQueueSize,
                .cullPending               = snap.cullPending,
                .observerServerSyncPending = backend->hasPendingObserverServerSync(),
            };
        };
        renderPort.renderChunkProgressCounter = visuals::getRenderChunkProgressCounter;
        return std::make_unique<exporting::OfflineRenderBoundary>(
            replay,
            std::move(renderPort),
            std::make_unique<exporting::OfflineRenderFrameExecutor>(replay, editor::graphics::gImGuiRenderer)
        );
    };
    return port;
}

} // namespace

WindowsReplaySessionAdapter::WindowsReplaySessionAdapter()
: mBackend(std::make_unique<replay::WindowsReplayBackend>()),
  mEngine(std::make_unique<core::replay::ReplayEngine>(*mBackend)),
  mExportService(
      std::make_unique<exporting::ReplayExportService>(
          *mEngine,
          makeExportCoordinatorPorts(),
          makeExportDriverPlatformPort(mBackend.get()),
          makeExportKeyframePorts(mEngine.get()),
          exporting::ReplayExportServiceOptions{
              .isFormatAvailable =
                  [](exporting::ExportFormat format) {
                      return format == exporting::ExportFormat::PngSequence
                          || exporting::FfmpegVideoWriter::isAvailable();
                  },
              .exportAvailable = true,
          }
      )
  ) {
    mEngine->setSaveLayoutPreferencesCallback([]() {
        if (auto* store = ports::tryPreferencesStore()) {
            auto const& rc = ports::platformHost().config().replay;
            store->saveReplayPreferences({rc.disableServerResourcePacks, rc.ignoredCustomPackets});
        }
    });
    mEngine->attachExportService(mExportService.get());
    mBackend->bindSession(this, mEngine.get());
    playback::replay::setActiveReplaySession(this);
    playback::replay::setActiveReplayHookBridge(mBackend.get());
}

WindowsReplaySessionAdapter::~WindowsReplaySessionAdapter() {
    if (playback::replay::tryActiveReplayHookBridge() == mBackend.get()) {
        playback::replay::setActiveReplayHookBridge(nullptr);
    }
    if (playback::replay::tryActiveReplaySession() == this) {
        playback::replay::setActiveReplaySession(nullptr);
    }
    mEngine->attachExportService(nullptr);
    mExportService.reset();
    mBackend->bindSession(nullptr, nullptr);
    mEngine.reset();
    mBackend.reset();
}

ports::ReplaySessionCapabilities WindowsReplaySessionAdapter::capabilities() const noexcept {
    return mEngine->capabilities();
}

ports::ServerResourcePackStatus WindowsReplaySessionAdapter::serverResourcePackStatus() const noexcept {
    auto const backendStatus = mBackend->serverResourcePackStatus();
    if (backendStatus != ports::ServerResourcePackStatus::None) {
        return backendStatus;
    }
    return mEngine->serverResourcePackStatus();
}

bool WindowsReplaySessionAdapter::start(std::filesystem::path const& filePath) { return mEngine->start(filePath); }

void WindowsReplaySessionAdapter::requestStop() { mEngine->requestStop(); }

bool WindowsReplaySessionAdapter::requestReloadCurrentReplay(int restoreTick) {
    return mEngine->requestReloadCurrentReplay(restoreTick);
}

bool WindowsReplaySessionAdapter::isActive() const noexcept { return mEngine->isActive(); }

bool WindowsReplaySessionAdapter::hasJoinedReplayWorld() const noexcept { return mEngine->hasJoinedReplayWorld(); }

bool WindowsReplaySessionAdapter::isReplayWorldReady() const { return mEngine->isReplayWorldReady(); }

bool WindowsReplaySessionAdapter::hasPendingReload() const noexcept { return mEngine->hasPendingReload(); }

std::filesystem::path WindowsReplaySessionAdapter::getReplayFilePath() const { return mEngine->getReplayFilePath(); }

bool WindowsReplaySessionAdapter::replayHasServerResourcePacks() const noexcept {
    return mBackend->replayHasServerResourcePacks() || mEngine->replayHasServerResourcePacks();
}

bool WindowsReplaySessionAdapter::loadedWithServerResourcePacksDisabled() const noexcept {
    return mBackend->loadedWithServerResourcePacksDisabled() || mEngine->loadedWithServerResourcePacksDisabled();
}

std::string WindowsReplaySessionAdapter::recordedGameVersion() const { return mEngine->recordedGameVersion(); }

core::format::ReplayCompatibilityReport WindowsReplaySessionAdapter::compatibilityReport() const {
    return mEngine->compatibilityReport();
}

bool WindowsReplaySessionAdapter::isPaused() const { return mEngine->isPaused(); }

bool WindowsReplaySessionAdapter::setPaused(bool paused) { return mEngine->setPaused(paused); }

int WindowsReplaySessionAdapter::getCurrentTick() const { return mEngine->getCurrentTick(); }

int WindowsReplaySessionAdapter::getAppliedReplayTick() const { return mEngine->getAppliedReplayTick(); }

int WindowsReplaySessionAdapter::getTotalTicks() const { return mEngine->getTotalTicks(); }

float WindowsReplaySessionAdapter::previewPartialTick() const noexcept { return mEngine->previewPartialTick(); }

bool WindowsReplaySessionAdapter::isSeekPending() const noexcept { return mEngine->isSeekPending(); }

void WindowsReplaySessionAdapter::requestSeek(int tick) { mEngine->requestSeek(tick); }

float WindowsReplaySessionAdapter::getPlaybackSpeed() const { return mEngine->getPlaybackSpeed(); }

void WindowsReplaySessionAdapter::adjustPlaybackSpeed(int direction) { mEngine->adjustPlaybackSpeed(direction); }

void WindowsReplaySessionAdapter::setPlaybackSpeed(float speed) { mEngine->setPlaybackSpeed(speed); }

void WindowsReplaySessionAdapter::setClipSpeedScale(float scale) noexcept { mEngine->setClipSpeedScale(scale); }

std::vector<int> WindowsReplaySessionAdapter::getDimensionTransitionTicks() const {
    return mEngine->getDimensionTransitionTicks();
}

void WindowsReplaySessionAdapter::setPreviewFreezeTrack(state::editing::model::FreezeTrack const& track) {
    mEngine->setPreviewFreezeTrack(track);
}

std::optional<core::replay::ReplaySampleTime> WindowsReplaySessionAdapter::getEntityRenderSampleTime() const noexcept {
    return mEngine->getEntityRenderSampleTime();
}

std::optional<core::replay::ReplaySampleTime> WindowsReplaySessionAdapter::getCameraRenderSampleTime() const noexcept {
    return mEngine->getCameraRenderSampleTime();
}

std::optional<keyframe::CameraRenderState> WindowsReplaySessionAdapter::sampleEntityAnchor(
    core::replay::ReplaySampleTime const& time,
    std::string const&                    choice
) const {
    return mEngine->sampleEntityAnchor(time, choice);
}

state::editing::model::Vec3 WindowsReplaySessionAdapter::clipCameraRay(
    state::editing::model::Vec3 const& anchor,
    state::editing::model::Vec3 const& target
) const {
    return mEngine->clipCameraRay(anchor, target);
}

void WindowsReplaySessionAdapter::setShotSubject(std::optional<std::string> subject) {
    mEngine->setShotSubject(std::move(subject));
}

keyframe::CameraRenderState WindowsReplaySessionAdapter::thirdPersonView(keyframe::CameraRenderState const& eye) const {
    return mEngine->thirdPersonView(eye);
}

void WindowsReplaySessionAdapter::publishCompatSnapshot() const { mEngine->publishCompatSnapshot(); }

std::optional<ports::CapturedCameraPose> WindowsReplaySessionAdapter::captureClientCamera() const {
    return mEngine->captureClientCamera();
}

ports::OrbitCameraSnapshot WindowsReplaySessionAdapter::thirdPersonOrbitSnapshot() const {
    return mEngine->thirdPersonOrbitSnapshot();
}

std::string WindowsReplaySessionAdapter::userReplaySubjectChoice() const { return mEngine->userReplaySubjectChoice(); }

void WindowsReplaySessionAdapter::setReplaySubjectChoice(std::string choice) {
    mEngine->setReplaySubjectChoice(std::move(choice));
}

std::optional<int64_t> WindowsReplaySessionAdapter::resolveReplaySubjectRawId(std::string const& choice) const {
    return mEngine->resolveReplaySubjectRawId(choice);
}

bool WindowsReplaySessionAdapter::isFollowingRecordedPlayer() const noexcept {
    return mEngine->isFollowingRecordedPlayer();
}

void WindowsReplaySessionAdapter::setFollowRecordedPlayer(bool follow) { mEngine->setFollowRecordedPlayer(follow); }

bool WindowsReplaySessionAdapter::isFollowThirdPerson() const noexcept { return mEngine->isFollowThirdPerson(); }

void WindowsReplaySessionAdapter::setFollowThirdPerson(bool thirdPerson) { mEngine->setFollowThirdPerson(thirdPerson); }

void WindowsReplaySessionAdapter::adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) {
    mEngine->adjustThirdPersonOrbit(deltaYaw, deltaPitch, deltaDistance);
}

void WindowsReplaySessionAdapter::adjustFreeCamera(
    float forward,
    float right,
    float up,
    float deltaYaw,
    float deltaPitch
) {
    mEngine->adjustFreeCamera(forward, right, up, deltaYaw, deltaPitch);
}

void WindowsReplaySessionAdapter::resetThirdPersonOrbit() { mEngine->resetThirdPersonOrbit(); }

void WindowsReplaySessionAdapter::requestParkObserver(keyframe::CameraRenderState const& pose) {
    mEngine->requestParkObserver(pose);
}

void WindowsReplaySessionAdapter::requestTeleportToRecordedPlayer() { mEngine->requestTeleportToRecordedPlayer(); }

std::vector<ports::ReplayPlayerInfo> WindowsReplaySessionAdapter::replayPlayers() const {
    return mEngine->replayPlayers();
}

uint64_t WindowsReplaySessionAdapter::entityBindingRevision() const { return mEngine->entityBindingRevision(); }

std::vector<ports::ReplayEntityInfo> WindowsReplaySessionAdapter::replayEntities() const {
    return mEngine->replayEntities();
}

void WindowsReplaySessionAdapter::setTimeOfDayOverride(std::optional<double> ticks) noexcept {
    mEngine->setTimeOfDayOverride(ticks);
}

void WindowsReplaySessionAdapter::setWeatherOverride(core::replay::ReplayWeatherMode mode) noexcept {
    mEngine->setWeatherOverride(mode);
}

void WindowsReplaySessionAdapter::enforceReplayWorldTime(std::optional<float> partialTickOverride) {
    mEngine->enforceReplayWorldTime(partialTickOverride);
}

void WindowsReplaySessionAdapter::setSolidSky(bool enabled, uint32_t color) noexcept {
    mEngine->setSolidSky(enabled, color);
}

void WindowsReplaySessionAdapter::applyEntityVisibility(
    state::editing::model::SceneVisibility const& visibility,
    uint64_t                                      subjectGeneration
) {
    mEngine->applyEntityVisibility(visibility, subjectGeneration);
}

void WindowsReplaySessionAdapter::clearEntityVisibility() { mEngine->clearEntityVisibility(); }

void WindowsReplaySessionAdapter::invalidateEntityVisibility() noexcept { mEngine->invalidateEntityVisibility(); }

bool WindowsReplaySessionAdapter::isExportAvailable() const { return mEngine->isExportAvailable(); }

bool WindowsReplaySessionAdapter::isExportFormatAvailable(exporting::ExportFormat format) const {
    return mEngine->isExportFormatAvailable(format);
}

bool WindowsReplaySessionAdapter::isExportActive() const { return mEngine->isExportActive(); }

exporting::ExportStatus WindowsReplaySessionAdapter::exportStatus() const { return mEngine->exportStatus(); }

void WindowsReplaySessionAdapter::setExportRendererAvailable(bool available) {
    mEngine->setExportRendererAvailable(available);
}

bool WindowsReplaySessionAdapter::startExport(
    exporting::ExportSettings                    settings,
    state::editing::model::EditorStateExt const& project,
    std::optional<std::string>                   cameraFallback
) {
    return mEngine->startExport(std::move(settings), project, std::move(cameraFallback));
}

void WindowsReplaySessionAdapter::failExport(exporting::ExportError error, std::string message) {
    mEngine->failExport(error, std::move(message));
}

void WindowsReplaySessionAdapter::cancelExport() { mEngine->cancelExport(); }

bool WindowsReplaySessionAdapter::pauseExport() { return mEngine->pauseExport(); }

bool WindowsReplaySessionAdapter::resumeExport() { return mEngine->resumeExport(); }

void WindowsReplaySessionAdapter::resetExport() { mEngine->resetExport(); }

void WindowsReplaySessionAdapter::tickExportBeforeClientUpdate() { mEngine->tickExportBeforeClientUpdate(); }

void WindowsReplaySessionAdapter::tickExportDuringGraphics() { mEngine->tickExportDuringGraphics(); }

void WindowsReplaySessionAdapter::tickExport() { mEngine->tickExport(); }

std::optional<keyframe::CameraRenderState> WindowsReplaySessionAdapter::currentCameraViewpoint() const noexcept {
    return mEngine->currentCameraViewpoint();
}

std::optional<keyframe::CameraRenderState> WindowsReplaySessionAdapter::exportCameraViewpoint() const noexcept {
    return mEngine->exportCameraViewpoint();
}

void WindowsReplaySessionAdapter::setExportCameraViewpoint(
    std::optional<keyframe::CameraRenderState> viewpoint
) noexcept {
    mEngine->setExportCameraViewpoint(viewpoint);
}

void WindowsReplaySessionAdapter::updateExportObserver(keyframe::CameraRenderState const& viewpoint) {
    mEngine->updateExportObserver(viewpoint);
}

void WindowsReplaySessionAdapter::setExportCompatCamera(
    state::editing::model::CameraKeyframeMode mode,
    std::optional<std::string>                subject
) {
    mEngine->setExportCompatCamera(mode, std::move(subject));
}

bool WindowsReplaySessionAdapter::beginExportTimeline(int startTick) { return mEngine->beginExportTimeline(startTick); }

bool WindowsReplaySessionAdapter::beginExportCutSeek(int targetTick, bool forceSnapshot) {
    return mEngine->beginExportCutSeek(targetTick, forceSnapshot);
}

ports::ReplayExportTickState WindowsReplaySessionAdapter::prepareExportTick(int targetTick) {
    return mEngine->prepareExportTick(targetTick);
}

bool WindowsReplaySessionAdapter::finishExportTimelineInitialization() {
    return mEngine->finishExportTimelineInitialization();
}

void WindowsReplaySessionAdapter::endExportTimeline() { mEngine->endExportTimeline(); }

bool WindowsReplaySessionAdapter::isDimensionTransitionPending() const noexcept {
    return mEngine->isDimensionTransitionPending();
}

bool WindowsReplaySessionAdapter::isReadyForExport() const { return mEngine->isReadyForExport(); }

void WindowsReplaySessionAdapter::setPreviewClipMuted(bool muted) noexcept { mEngine->setPreviewClipMuted(muted); }

float WindowsReplaySessionAdapter::previewAudioVolume() const noexcept { return mEngine->previewAudioVolume(); }

bool WindowsReplaySessionAdapter::isPreviewAudioMuted() const noexcept { return mEngine->isPreviewAudioMuted(); }

void WindowsReplaySessionAdapter::updateExternalAudioPreview(
    state::editing::model::EditorStateExt const& project,
    long double                                  replayTick,
    bool                                         playing,
    bool                                         seeking,
    bool                                         exporting,
    float                                        masterVolume,
    bool                                         masterMuted
) {
    mEngine->updateExternalAudioPreview(project, replayTick, playing, seeking, exporting, masterVolume, masterMuted);
}

void WindowsReplaySessionAdapter::stopExternalAudioPreview() { mEngine->stopExternalAudioPreview(); }

void WindowsReplaySessionAdapter::saveLayoutPreferences() { mEngine->saveLayoutPreferences(); }

} // namespace playback::platform::windows
