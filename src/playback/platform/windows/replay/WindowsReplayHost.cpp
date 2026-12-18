#include "playback/platform/windows/replay/WindowsReplayHost.h"

#include "playback/core/replay/ReplayEngine.h"
#include "playback/exporting/ReplayExportService.h"
#include "playback/platform/windows/mc/WindowsProviderBindings.h"
#include "playback/platform/windows/recording/WindowsNativeViewSampler.h"
#include "playback/platform/windows/replay/WindowsNativeChunkInjection.h"
#include "playback/platform/windows/replay/WindowsNativeEntityView.h"
#include "playback/platform/windows/replay/WindowsNativeObserverCamera.h"
#include "playback/platform/windows/replay/WindowsNativeWorldLaunch.h"
#include "playback/platform/windows/replay/WindowsReplayContext.h"
#include "playback/platform/windows/runtime/WindowsGameRuntime.h"
#include "playback/ports/IPreferencesStore.h"
#include "playback/ports/NativeReplayPorts.h"
#include "playback/ports/PlatformHost.h"

#include <functional>
#include <utility>

namespace playback::platform::windows::replay {

WindowsReplayHost::WindowsReplayHost()
: mContext(std::make_unique<WindowsReplayContext>()),
  mRuntime(std::make_unique<WindowsGameRuntime>()) {
    mRuntime->markGameThread();
    mRuntime->setReplayContext(mContext.get());
    mRuntime->setFovProvider(&recording::WindowsNativeViewSampler::latestRenderedFov);
    mWorldLaunch    = std::make_unique<WindowsNativeWorldLaunch>(*mContext);
    mChunkInjection = std::make_unique<WindowsNativeChunkInjection>(*mContext);
    mEntityView     = std::make_unique<WindowsNativeEntityView>(*mContext);
    mObserverCamera = std::make_unique<WindowsNativeObserverCamera>(*mContext, [rt = mRuntime.get()] {
        rt->primeWeatherRendererIfNeeded();
    });
    mc::WindowsReplayBindings bindings;
    bindings.runtime     = mRuntime.get();
    bindings.replayPorts = ports::NativeReplayPorts{
        .worldLaunch    = mWorldLaunch.get(),
        .chunkInjection = mChunkInjection.get(),
        .entityView     = mEntityView.get(),
        .observerCamera = mObserverCamera.get(),
    };
    bindings.enqueueGameThread = [this](std::function<void()> task) { mRuntime->enqueueGameThread(std::move(task)); };
    bindings.isOnGameThread    = [this] { return mRuntime->isOnGameThread(); };
    try {
        mc::attachWindowsReplayBindings(game::activeContext(), std::move(bindings));
        mAttached = true;
        mEngine   = std::make_unique<core::replay::ReplayEngine>(game::activeContext());
        mEngine->openIngress();
        mWorldLaunch->setOnRestoreSeekRequested([this](uint64_t tick) {
            if (mEngine) mEngine->requestSeek(static_cast<int>(tick));
        });
        mChunkInjection->attachToContext();
        initExportService();
        mEngine->setSaveLayoutPreferencesCallback([] {
            if (auto* store = ports::tryPreferencesStore()) {
                auto const rc = ports::platformHost().configSnapshot().replay;
                store->saveReplayPreferences({rc.disableServerResourcePacks, rc.ignoredCustomPackets});
            }
        });
        mEngine->attachExportService(mExportService.get());
    } catch (...) {
        if (mEngine) mEngine->closeIngress();
        mc::detachWindowsReplayBindings(game::activeContext());
        throw;
    }
    playback::replay::setActiveReplaySession(this);
    playback::replay::setActiveReplayHookBridge(this);
}

WindowsReplayHost::~WindowsReplayHost() { teardown(); }

void WindowsReplayHost::stopForDisable() {
    if (mStopped) return;
    mEngine->closeIngress();
    mWorldLaunch->setOnRestoreSeekRequested({});
    mEngine->requestStop();
    mStopped = true;
}

void WindowsReplayHost::shutdown() {
    if (!mAttached) return;
    stopForDisable();
    mc::detachWindowsReplayBindings(game::activeContext());
    mAttached = false;
}

void WindowsReplayHost::teardown() {
    if (playback::replay::tryActiveReplayHookBridge() == this) playback::replay::setActiveReplayHookBridge(nullptr);
    if (playback::replay::tryActiveReplaySession() == this) playback::replay::setActiveReplaySession(nullptr);

    shutdown();
    mEngine->attachExportService(nullptr);
    mExportService.reset();
    // Release queued work while the engine can still receive completions.
    mRuntime->setReplayContext(nullptr);
    mEngine.reset();
    mObserverCamera->resetForSessionEnd();
    mObserverCamera.reset();
    mEntityView->resetForSessionEnd();
    mEntityView.reset();
    // The chunk port detaches callbacks and releases retained chunks in its destructor.
    mChunkInjection->clearPendingInjectionQueues();
    mChunkInjection.reset();
    mWorldLaunch->resetForSessionEnd();
    mWorldLaunch.reset();
    mRuntime.reset();
    mContext.reset();
}

void WindowsReplayHost::syncObserverRenderStateToContext() {
    auto const snap = mEngine->observerRenderSnapshot();
    if (mRuntime->isOnGameThread() && mEngine->hasJoinedReplayWorld()) {
        mEngine->driver().syncNativeFollowPresentation(
            snap.effectiveSubjectId,
            snap.followViewActive,
            snap.followingRecorder,
            snap.thirdPerson
        );
    }
    mContext->publishObserverRenderState(
        CoreObserverRenderState{
            .followViewActive      = snap.followViewActive,
            .effectiveSubjectId    = snap.effectiveSubjectId,
            .followingRecorder     = snap.followingRecorder,
            .thirdPerson           = snap.thirdPerson,
            .evaluatedCamera       = snap.evaluatedCamera,
            .eyeAnchor             = snap.eyeAnchor,
            .parkPending           = snap.parkPending,
            .bindingRevision       = snap.bindingRevision,
            .waitingForScreenClose = snap.waitingForScreenClose,
        }
    );
}

ports::ReplaySessionCapabilities WindowsReplayHost::capabilities() const noexcept { return mEngine->capabilities(); }

ports::ServerResourcePackStatus WindowsReplayHost::serverResourcePackStatus() const noexcept {
    auto const status = mWorldLaunch->serverResourcePackStatus();
    return status != ports::ServerResourcePackStatus::None ? status : mEngine->serverResourcePackStatus();
}

bool WindowsReplayHost::start(std::filesystem::path const& filePath) { return mEngine->start(filePath); }
void WindowsReplayHost::requestStop() { mEngine->requestStop(); }
bool WindowsReplayHost::requestReloadCurrentReplay(int restoreTick) {
    return mEngine->requestReloadCurrentReplay(restoreTick);
}
bool WindowsReplayHost::isActive() const noexcept { return mEngine->isActive(); }
bool WindowsReplayHost::hasJoinedReplayWorld() const noexcept { return mEngine->hasJoinedReplayWorld(); }
bool WindowsReplayHost::isReplayWorldReady() const { return mEngine->isReplayWorldReady(); }
bool WindowsReplayHost::hasPendingReload() const noexcept { return mEngine->hasPendingReload(); }
std::filesystem::path WindowsReplayHost::getReplayFilePath() const { return mEngine->getReplayFilePath(); }

bool WindowsReplayHost::replayHasServerResourcePacks() const noexcept {
    return mWorldLaunch->serverResourcePackStatus() != ports::ServerResourcePackStatus::None
        || mEngine->replayHasServerResourcePacks();
}

bool WindowsReplayHost::loadedWithServerResourcePacksDisabled() const noexcept {
    return mWorldLaunch->serverResourcePackStatus() == ports::ServerResourcePackStatus::Skipped
        || mEngine->loadedWithServerResourcePacksDisabled();
}

std::string WindowsReplayHost::recordedGameVersion() const { return mEngine->recordedGameVersion(); }
core::format::ReplayCompatibilityReport WindowsReplayHost::compatibilityReport() const {
    return mEngine->compatibilityReport();
}

bool             WindowsReplayHost::isPaused() const { return mEngine->isPaused(); }
bool             WindowsReplayHost::setPaused(bool paused) { return mEngine->setPaused(paused); }
int              WindowsReplayHost::getCurrentTick() const { return mEngine->getCurrentTick(); }
int              WindowsReplayHost::getAppliedReplayTick() const { return mEngine->getAppliedReplayTick(); }
int              WindowsReplayHost::getTotalTicks() const { return mEngine->getTotalTicks(); }
float            WindowsReplayHost::previewPartialTick() const noexcept { return mEngine->previewPartialTick(); }
bool             WindowsReplayHost::isSeekPending() const noexcept { return mEngine->isSeekPending(); }
void             WindowsReplayHost::requestSeek(int tick) { mEngine->requestSeek(tick); }
float            WindowsReplayHost::getPlaybackSpeed() const { return mEngine->getPlaybackSpeed(); }
void             WindowsReplayHost::adjustPlaybackSpeed(int direction) { mEngine->adjustPlaybackSpeed(direction); }
void             WindowsReplayHost::setPlaybackSpeed(float speed) { mEngine->setPlaybackSpeed(speed); }
void             WindowsReplayHost::setClipSpeedScale(float scale) noexcept { mEngine->setClipSpeedScale(scale); }
std::vector<int> WindowsReplayHost::getDimensionTransitionTicks() const {
    return mEngine->getDimensionTransitionTicks();
}

void WindowsReplayHost::setPreviewFreezeTrack(state::editing::model::FreezeTrack const& track) {
    mEngine->setPreviewFreezeTrack(track);
}
std::optional<core::replay::ReplaySampleTime> WindowsReplayHost::getEntityRenderSampleTime() const noexcept {
    return mEngine->getEntityRenderSampleTime();
}
std::optional<core::replay::ReplaySampleTime> WindowsReplayHost::getCameraRenderSampleTime() const noexcept {
    return mEngine->getCameraRenderSampleTime();
}
std::optional<keyframe::CameraRenderState>
WindowsReplayHost::sampleEntityAnchor(core::replay::ReplaySampleTime const& time, std::string const& choice) const {
    return mEngine->sampleEntityAnchor(time, choice);
}
state::editing::model::Vec3 WindowsReplayHost::clipCameraRay(
    state::editing::model::Vec3 const& anchor,
    state::editing::model::Vec3 const& target
) const {
    return mEngine->clipCameraRay(anchor, target);
}
void WindowsReplayHost::setShotSubject(std::optional<std::string> subject) {
    mEngine->setShotSubject(std::move(subject));
}
keyframe::CameraRenderState WindowsReplayHost::thirdPersonView(keyframe::CameraRenderState const& eye) const {
    return mEngine->thirdPersonView(eye);
}
void WindowsReplayHost::publishCompatSnapshot() const { mEngine->publishCompatSnapshot(); }
std::optional<ports::CapturedCameraPose> WindowsReplayHost::captureClientCamera() const {
    return mEngine->captureClientCamera();
}
ports::OrbitCameraSnapshot WindowsReplayHost::thirdPersonOrbitSnapshot() const {
    return mEngine->thirdPersonOrbitSnapshot();
}
std::string WindowsReplayHost::userReplaySubjectChoice() const { return mEngine->userReplaySubjectChoice(); }
void        WindowsReplayHost::setReplaySubjectChoice(std::string choice) {
    mEngine->setReplaySubjectChoice(std::move(choice));
}
std::optional<int64_t> WindowsReplayHost::resolveReplaySubjectRawId(std::string const& choice) const {
    return mEngine->resolveReplaySubjectRawId(choice);
}
bool WindowsReplayHost::isFollowingRecordedPlayer() const noexcept { return mEngine->isFollowingRecordedPlayer(); }
void WindowsReplayHost::setFollowRecordedPlayer(bool follow) { mEngine->setFollowRecordedPlayer(follow); }
bool WindowsReplayHost::isFollowThirdPerson() const noexcept { return mEngine->isFollowThirdPerson(); }
void WindowsReplayHost::setFollowThirdPerson(bool thirdPerson) { mEngine->setFollowThirdPerson(thirdPerson); }
void WindowsReplayHost::adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) {
    mEngine->adjustThirdPersonOrbit(deltaYaw, deltaPitch, deltaDistance);
}
void WindowsReplayHost::adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) {
    mEngine->adjustFreeCamera(forward, right, up, deltaYaw, deltaPitch);
}
void WindowsReplayHost::resetThirdPersonOrbit() { mEngine->resetThirdPersonOrbit(); }
void WindowsReplayHost::requestParkObserver(keyframe::CameraRenderState const& pose) {
    mEngine->requestParkObserver(pose);
}
void WindowsReplayHost::requestTeleportToRecordedPlayer() { mEngine->requestTeleportToRecordedPlayer(); }
std::vector<ports::ReplayPlayerInfo> WindowsReplayHost::replayPlayers() const { return mEngine->replayPlayers(); }
std::vector<ports::ReplayEntityInfo> WindowsReplayHost::replayEntities() const { return mEngine->replayEntities(); }
uint64_t WindowsReplayHost::entityBindingRevision() const { return mEngine->entityBindingRevision(); }

void WindowsReplayHost::setTimeOfDayOverride(std::optional<double> ticks) noexcept {
    mEngine->setTimeOfDayOverride(ticks);
}
void WindowsReplayHost::setWeatherOverride(core::replay::ReplayWeatherMode mode) noexcept {
    mEngine->setWeatherOverride(mode);
}
void WindowsReplayHost::enforceReplayWorldTime(std::optional<float> partialTickOverride) {
    mEngine->enforceReplayWorldTime(partialTickOverride);
}
void WindowsReplayHost::setSolidSky(bool enabled, uint32_t color) noexcept { mEngine->setSolidSky(enabled, color); }
void WindowsReplayHost::applyEntityVisibility(
    state::editing::model::SceneVisibility const& visibility,
    uint64_t                                      subjectGeneration
) {
    mEngine->applyEntityVisibility(visibility, subjectGeneration);
}
void WindowsReplayHost::clearEntityVisibility() { mEngine->clearEntityVisibility(); }
void WindowsReplayHost::invalidateEntityVisibility() noexcept { mEngine->invalidateEntityVisibility(); }

bool WindowsReplayHost::isExportAvailable() const { return mEngine->isExportAvailable(); }
bool WindowsReplayHost::isExportFormatAvailable(exporting::ExportFormat format) const {
    return mEngine->isExportFormatAvailable(format);
}
bool                    WindowsReplayHost::isExportActive() const { return mEngine->isExportActive(); }
exporting::ExportStatus WindowsReplayHost::exportStatus() const { return mEngine->exportStatus(); }
void WindowsReplayHost::setExportRendererAvailable(bool available) { mEngine->setExportRendererAvailable(available); }
bool WindowsReplayHost::startExport(
    exporting::ExportSettings                    settings,
    state::editing::model::EditorStateExt const& project,
    std::optional<std::string>                   cameraFallback
) {
    return mEngine->startExport(std::move(settings), project, std::move(cameraFallback));
}
void WindowsReplayHost::failExport(exporting::ExportError error, std::string message) {
    mEngine->failExport(error, std::move(message));
}
void WindowsReplayHost::cancelExport() { mEngine->cancelExport(); }
bool WindowsReplayHost::pauseExport() { return mEngine->pauseExport(); }
bool WindowsReplayHost::resumeExport() { return mEngine->resumeExport(); }
void WindowsReplayHost::resetExport() { mEngine->resetExport(); }
void WindowsReplayHost::tickExportBeforeClientUpdate() { mEngine->tickExportBeforeClientUpdate(); }
void WindowsReplayHost::tickExportDuringGraphics() { mEngine->tickExportDuringGraphics(); }
void WindowsReplayHost::tickExport() { mEngine->tickExport(); }

std::optional<keyframe::CameraRenderState> WindowsReplayHost::currentCameraViewpoint() const noexcept {
    return mEngine->currentCameraViewpoint();
}
std::optional<keyframe::CameraRenderState> WindowsReplayHost::exportCameraViewpoint() const noexcept {
    return mEngine->exportCameraViewpoint();
}
void WindowsReplayHost::setExportCameraViewpoint(std::optional<keyframe::CameraRenderState> viewpoint) noexcept {
    mEngine->setExportCameraViewpoint(viewpoint);
}
void WindowsReplayHost::updateExportObserver(keyframe::CameraRenderState const& viewpoint) {
    mEngine->updateExportObserver(viewpoint);
}
void WindowsReplayHost::setExportCompatCamera(
    state::editing::model::CameraKeyframeMode mode,
    std::optional<std::string>                subject
) {
    mEngine->setExportCompatCamera(mode, std::move(subject));
}
bool WindowsReplayHost::beginExportTimeline(int startTick) { return mEngine->beginExportTimeline(startTick); }
bool WindowsReplayHost::beginExportCutSeek(int targetTick, bool forceSnapshot) {
    return mEngine->beginExportCutSeek(targetTick, forceSnapshot);
}
ports::ReplayExportTickState WindowsReplayHost::prepareExportTick(int targetTick) {
    return mEngine->prepareExportTick(targetTick);
}
bool WindowsReplayHost::finishExportTimelineInitialization() { return mEngine->finishExportTimelineInitialization(); }
void WindowsReplayHost::endExportTimeline() { mEngine->endExportTimeline(); }
bool WindowsReplayHost::isDimensionTransitionPending() const noexcept {
    return mEngine->isDimensionTransitionPending();
}
bool WindowsReplayHost::isReadyForExport() const { return mEngine->isReadyForExport(); }

void  WindowsReplayHost::setPreviewClipMuted(bool muted) noexcept { mEngine->setPreviewClipMuted(muted); }
float WindowsReplayHost::previewAudioVolume() const noexcept { return mEngine->previewAudioVolume(); }
bool  WindowsReplayHost::isPreviewAudioMuted() const noexcept { return mEngine->isPreviewAudioMuted(); }
void  WindowsReplayHost::updateExternalAudioPreview(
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
void WindowsReplayHost::stopExternalAudioPreview() { mEngine->stopExternalAudioPreview(); }
void WindowsReplayHost::saveLayoutPreferences() { mEngine->saveLayoutPreferences(); }

} // namespace playback::platform::windows::replay
