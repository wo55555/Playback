#include "playback/platform/windows/WindowsReplaySessionAdapter.h"

#include "playback/audio/ExportAudioCapture.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/exporting/ExportDriverPlatformPort.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/exporting/OfflineRenderBoundary.h"
#include "playback/exporting/OfflineRenderFrameExecutor.h"
#include "playback/exporting/OfflineRenderPlatformPort.h"
#include "playback/exporting/PngSequenceWriter.h"
#include "playback/exporting/ReplayExportService.h"
#include "playback/keyframe/FirstPersonView.h"
#include "playback/platform/windows/render/ImGuiRenderer.h"
#include "playback/replay/ReplaySession.h"
#include "playback/replay/WindowsReplayHookBridge.h"
#include "playback/state/EditorLayoutStore.h"
#include "playback/visuals/ClientCameraCapture.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include <utility>

namespace playback::platform::windows {

namespace {

[[nodiscard]] replay::ReplayCameraViewpoint toReplayViewpoint(keyframe::CameraRenderState const& state) noexcept {
    replay::ReplayCameraViewpoint viewpoint;
    viewpoint.x     = state.x;
    viewpoint.y     = state.y;
    viewpoint.z     = state.z;
    viewpoint.pitch = state.pitch;
    viewpoint.yaw   = state.yaw;
    viewpoint.roll  = state.roll;
    viewpoint.fov   = state.fov;
    return viewpoint;
}

[[nodiscard]] keyframe::CameraRenderState toRenderState(replay::ReplayCameraViewpoint const& viewpoint) noexcept {
    keyframe::CameraRenderState state;
    state.x     = viewpoint.x;
    state.y     = viewpoint.y;
    state.z     = viewpoint.z;
    state.yaw   = viewpoint.yaw;
    state.pitch = viewpoint.pitch;
    state.roll  = viewpoint.roll;
    state.fov   = viewpoint.fov;
    return state;
}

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

[[nodiscard]] exporting::ExportDriverPlatformPort makeExportDriverPlatformPort() {
    auto port               = exporting::makeWindowsExportDriverPlatformPort();
    port.makeRenderBoundary = [](ports::IReplaySession& replay) {
        return std::make_unique<exporting::OfflineRenderBoundary>(
            replay,
            exporting::makeWindowsOfflineRenderPlatformPort(editor::graphics::gImGuiRenderer),
            std::make_unique<exporting::OfflineRenderFrameExecutor>(replay, editor::graphics::gImGuiRenderer)
        );
    };
    return port;
}

} // namespace

WindowsReplaySessionAdapter::WindowsReplaySessionAdapter()
: mExportService(
      std::make_unique<exporting::ReplayExportService>(
          *this,
          makeExportCoordinatorPorts(),
          makeExportDriverPlatformPort(),
          makeExportKeyframePorts(this),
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
    replay::setActiveReplaySession(this);
    replay::setActiveReplayHookBridge(&replay::ReplaySession::getInstance());
}

WindowsReplaySessionAdapter::~WindowsReplaySessionAdapter() {
    if (replay::tryActiveReplaySession() == this) {
        replay::setActiveReplaySession(nullptr);
    }
    if (replay::tryActiveReplayHookBridge() == &replay::ReplaySession::getInstance()) {
        replay::setActiveReplayHookBridge(nullptr);
    }
}

bool WindowsReplaySessionAdapter::start(std::filesystem::path const& filePath) {
    return replay::ReplaySession::getInstance().start(filePath);
}

void WindowsReplaySessionAdapter::requestStop() { replay::ReplaySession::getInstance().requestStop(); }

bool WindowsReplaySessionAdapter::requestReloadCurrentReplay(int restoreTick) {
    return replay::ReplaySession::getInstance().requestReloadCurrentReplay(restoreTick);
}

bool WindowsReplaySessionAdapter::isActive() const noexcept { return replay::ReplaySession::getInstance().isActive(); }

bool WindowsReplaySessionAdapter::hasJoinedReplayWorld() const noexcept {
    return replay::ReplaySession::getInstance().hasJoinedReplayWorld();
}

bool WindowsReplaySessionAdapter::isReplayWorldReady() const {
    return replay::ReplaySession::getInstance().isReplayWorldReady();
}

bool WindowsReplaySessionAdapter::hasPendingReload() const noexcept {
    return replay::ReplaySession::getInstance().hasPendingReload();
}

std::filesystem::path WindowsReplaySessionAdapter::getReplayFilePath() const {
    return replay::ReplaySession::getInstance().getReplayFilePath();
}

bool WindowsReplaySessionAdapter::replayHasServerResourcePacks() const noexcept {
    return replay::ReplaySession::getInstance().replayHasServerResourcePacks();
}

bool WindowsReplaySessionAdapter::loadedWithServerResourcePacksDisabled() const noexcept {
    return replay::ReplaySession::getInstance().loadedWithServerResourcePacksDisabled();
}

std::string WindowsReplaySessionAdapter::recordedGameVersion() const {
    return replay::ReplaySession::getInstance().recordedGameVersion();
}

core::format::ReplayCompatibilityReport WindowsReplaySessionAdapter::compatibilityReport() const {
    return replay::ReplaySession::getInstance().compatibilityReport();
}

bool WindowsReplaySessionAdapter::isPaused() const { return replay::ReplaySession::getInstance().isPaused(); }

bool WindowsReplaySessionAdapter::setPaused(bool paused) {
    return replay::ReplaySession::getInstance().setPaused(paused);
}

int WindowsReplaySessionAdapter::getCurrentTick() const {
    return replay::ReplaySession::getInstance().getCurrentTick();
}

int WindowsReplaySessionAdapter::getAppliedReplayTick() const {
    return replay::ReplaySession::getInstance().getAppliedReplayTick();
}

int WindowsReplaySessionAdapter::getTotalTicks() const { return replay::ReplaySession::getInstance().getTotalTicks(); }

float WindowsReplaySessionAdapter::previewPartialTick() const noexcept {
    return replay::ReplaySession::getInstance().previewPartialTick();
}

bool WindowsReplaySessionAdapter::isSeekPending() const noexcept {
    return replay::ReplaySession::getInstance().isSeekPending();
}

void WindowsReplaySessionAdapter::requestSeek(int tick) { replay::ReplaySession::getInstance().requestSeek(tick); }

float WindowsReplaySessionAdapter::getPlaybackSpeed() const {
    return replay::ReplaySession::getInstance().getPlaybackSpeed();
}

void WindowsReplaySessionAdapter::adjustPlaybackSpeed(int direction) {
    replay::ReplaySession::getInstance().adjustPlaybackSpeed(direction);
}

void WindowsReplaySessionAdapter::setPlaybackSpeed(float speed) {
    replay::ReplaySession::getInstance().setPlaybackSpeed(speed);
}

void WindowsReplaySessionAdapter::setClipSpeedScale(float scale) noexcept {
    replay::ReplaySession::getInstance().setClipSpeedScale(scale);
}

std::vector<int> WindowsReplaySessionAdapter::getDimensionTransitionTicks() const {
    return replay::ReplaySession::getInstance().getDimensionTransitionTicks();
}

void WindowsReplaySessionAdapter::setPreviewFreezeTrack(state::editing::model::FreezeTrack const& track) {
    replay::ReplaySession::getInstance().setPreviewFreezeTrack(track);
}

std::optional<core::replay::ReplaySampleTime> WindowsReplaySessionAdapter::getEntityRenderSampleTime() const noexcept {
    return replay::ReplaySession::getInstance().getEntityRenderSampleTime();
}

std::optional<core::replay::ReplaySampleTime> WindowsReplaySessionAdapter::getCameraRenderSampleTime() const noexcept {
    return replay::ReplaySession::getInstance().getCameraRenderSampleTime();
}

std::optional<keyframe::CameraRenderState> WindowsReplaySessionAdapter::sampleEntityAnchor(
    core::replay::ReplaySampleTime const& time,
    std::string const&                    choice
) const {
    return replay::ReplaySession::getInstance().sampleEntityAnchor(time, choice);
}

state::editing::model::Vec3 WindowsReplaySessionAdapter::clipCameraRay(
    state::editing::model::Vec3 const& anchor,
    state::editing::model::Vec3 const& target
) const {
    return replay::ReplaySession::getInstance().clipCameraRay(anchor, target);
}

void WindowsReplaySessionAdapter::setShotSubject(std::optional<std::string> subject) {
    replay::ReplaySession::getInstance().setShotSubject(std::move(subject));
}

keyframe::CameraRenderState WindowsReplaySessionAdapter::thirdPersonView(keyframe::CameraRenderState const& eye) const {
    return replay::ReplaySession::getInstance().thirdPersonView(eye);
}

void WindowsReplaySessionAdapter::publishCompatSnapshot() const {
    replay::ReplaySession::getInstance().publishCompatSnapshot();
}

std::optional<ports::CapturedCameraPose> WindowsReplaySessionAdapter::captureClientCamera() const {
    auto const captured = visuals::captureClientCamera();
    if (!captured) return std::nullopt;
    ports::CapturedCameraPose pose;
    pose.x     = captured->x;
    pose.y     = captured->y;
    pose.z     = captured->z;
    pose.yaw   = captured->yaw;
    pose.pitch = captured->pitch;
    pose.roll  = captured->roll;
    pose.fov   = captured->fov;
    return pose;
}

ports::OrbitCameraSnapshot WindowsReplaySessionAdapter::thirdPersonOrbitSnapshot() const {
    auto const                 orbit = replay::ReplaySession::getInstance().thirdPersonOrbitSnapshot();
    ports::OrbitCameraSnapshot snapshot;
    snapshot.offset   = orbit.offset;
    snapshot.distance = orbit.distance;
    snapshot.yaw      = orbit.yaw;
    snapshot.pitch    = orbit.pitch;
    snapshot.fov      = orbit.fov;
    return snapshot;
}

std::string WindowsReplaySessionAdapter::userReplaySubjectChoice() const {
    return replay::ReplaySession::getInstance().userReplaySubjectChoice();
}

void WindowsReplaySessionAdapter::setReplaySubjectChoice(std::string choice) {
    replay::ReplaySession::getInstance().setReplaySubjectChoice(std::move(choice));
}

std::optional<int64_t> WindowsReplaySessionAdapter::resolveReplaySubjectRawId(std::string const& choice) const {
    return replay::ReplaySession::getInstance().resolveReplaySubjectRawId(choice);
}

bool WindowsReplaySessionAdapter::isFollowingRecordedPlayer() const noexcept {
    return replay::ReplaySession::getInstance().isFollowingRecordedPlayer();
}

void WindowsReplaySessionAdapter::setFollowRecordedPlayer(bool follow) {
    replay::ReplaySession::getInstance().setFollowRecordedPlayer(follow);
}

bool WindowsReplaySessionAdapter::isFollowThirdPerson() const noexcept {
    return replay::ReplaySession::getInstance().isFollowThirdPerson();
}

void WindowsReplaySessionAdapter::setFollowThirdPerson(bool thirdPerson) {
    replay::ReplaySession::getInstance().setFollowThirdPerson(thirdPerson);
}

void WindowsReplaySessionAdapter::adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) {
    replay::ReplaySession::getInstance().adjustThirdPersonOrbit(deltaYaw, deltaPitch, deltaDistance);
}

void WindowsReplaySessionAdapter::adjustFreeCamera(
    float forward,
    float right,
    float up,
    float deltaYaw,
    float deltaPitch
) {
    replay::ReplaySession::getInstance().adjustFreeCamera(forward, right, up, deltaYaw, deltaPitch);
}

void WindowsReplaySessionAdapter::resetThirdPersonOrbit() {
    replay::ReplaySession::getInstance().resetThirdPersonOrbit();
}

void WindowsReplaySessionAdapter::requestParkObserver(keyframe::CameraRenderState const& pose) {
    replay::ReplaySession::getInstance().requestParkObserver(pose);
}

void WindowsReplaySessionAdapter::requestTeleportToRecordedPlayer() {
    replay::ReplaySession::getInstance().requestTeleportToRecordedPlayer();
}

std::vector<ports::ReplayPlayerInfo> WindowsReplaySessionAdapter::replayPlayers() const {
    auto                                 source = replay::ReplaySession::getInstance().replayPlayers();
    std::vector<ports::ReplayPlayerInfo> result;
    result.reserve(source.size());
    for (auto& entry : source) {
        ports::ReplayPlayerInfo info;
        info.uuid     = std::move(entry.uuid);
        info.name     = std::move(entry.name);
        info.recorder = entry.recorder;
        info.present  = entry.present;
        result.push_back(std::move(info));
    }
    return result;
}

std::vector<ports::ReplayEntityInfo> WindowsReplaySessionAdapter::replayEntities() const {
    auto                                 source = replay::ReplaySession::getInstance().replayEntities();
    std::vector<ports::ReplayEntityInfo> result;
    result.reserve(source.size());
    for (auto& entry : source) {
        ports::ReplayEntityInfo info;
        info.choice   = std::move(entry.choice);
        info.label    = std::move(entry.label);
        info.filter   = entry.filter;
        info.x        = entry.x;
        info.y        = entry.y;
        info.z        = entry.z;
        info.height   = entry.height;
        info.distance = entry.distance;
        info.recorder = entry.recorder;
        info.player   = entry.player;
        info.mob      = entry.mob;
        result.push_back(std::move(info));
    }
    return result;
}

void WindowsReplaySessionAdapter::setTimeOfDayOverride(std::optional<double> ticks) noexcept {
    replay::ReplaySession::getInstance().setTimeOfDayOverride(ticks);
}

void WindowsReplaySessionAdapter::setWeatherOverride(core::replay::ReplayWeatherMode mode) noexcept {
    replay::ReplaySession::getInstance().setWeatherOverride(mode);
}

void WindowsReplaySessionAdapter::enforceReplayWorldTime(std::optional<float> partialTickOverride) {
    replay::ReplaySession::getInstance().enforceReplayWorldTime(partialTickOverride);
}

void WindowsReplaySessionAdapter::setSolidSky(bool enabled, uint32_t color) noexcept {
    visuals::setReplaySolidSky(enabled, color);
}

void WindowsReplaySessionAdapter::applyEntityVisibility(
    state::editing::model::SceneVisibility const& visibility,
    uint64_t                                      subjectGeneration
) {
    mEntityVisibility.apply(replay::ReplaySession::getInstance(), visibility, static_cast<size_t>(subjectGeneration));
}

void WindowsReplaySessionAdapter::clearEntityVisibility() { mEntityVisibility.clear(); }

void WindowsReplaySessionAdapter::invalidateEntityVisibility() noexcept { mEntityVisibility.invalidate(); }

bool WindowsReplaySessionAdapter::isExportAvailable() const {
    return mExportService && mExportService->isExportAvailable();
}

bool WindowsReplaySessionAdapter::isExportFormatAvailable(exporting::ExportFormat format) const {
    return mExportService && mExportService->isExportFormatAvailable(format);
}

bool WindowsReplaySessionAdapter::isExportActive() const { return mExportService && mExportService->isExportActive(); }

exporting::ExportStatus WindowsReplaySessionAdapter::exportStatus() const {
    return mExportService ? mExportService->exportStatus() : exporting::ExportStatus{};
}

void WindowsReplaySessionAdapter::setExportRendererAvailable(bool available) {
    if (mExportService) mExportService->setExportRendererAvailable(available);
}

bool WindowsReplaySessionAdapter::startExport(
    exporting::ExportSettings                    settings,
    state::editing::model::EditorStateExt const& project,
    std::optional<std::string>                   cameraFallback
) {
    return mExportService && mExportService->startExport(std::move(settings), project, std::move(cameraFallback));
}

void WindowsReplaySessionAdapter::failExport(exporting::ExportError error, std::string message) {
    if (mExportService) mExportService->failExport(error, std::move(message));
}

void WindowsReplaySessionAdapter::cancelExport() {
    if (mExportService) mExportService->cancelExport();
}

bool WindowsReplaySessionAdapter::pauseExport() { return mExportService && mExportService->pauseExport(); }

bool WindowsReplaySessionAdapter::resumeExport() { return mExportService && mExportService->resumeExport(); }

void WindowsReplaySessionAdapter::resetExport() {
    if (mExportService) mExportService->resetExport();
}

void WindowsReplaySessionAdapter::tickExportBeforeClientUpdate() {
    if (mExportService) mExportService->tickExportBeforeClientUpdate();
}

void WindowsReplaySessionAdapter::tickExportDuringGraphics() {
    if (mExportService) mExportService->tickExportDuringGraphics();
}

void WindowsReplaySessionAdapter::tickExport() {
    if (mExportService) mExportService->tickExport();
}

std::optional<keyframe::CameraRenderState> WindowsReplaySessionAdapter::currentCameraViewpoint() const noexcept {
    auto const viewpoint = replay::ReplaySession::getInstance().currentCameraViewpoint();
    if (!viewpoint) return std::nullopt;
    return toRenderState(*viewpoint);
}

std::optional<keyframe::CameraRenderState> WindowsReplaySessionAdapter::exportCameraViewpoint() const noexcept {
    auto const viewpoint = replay::ReplaySession::getInstance().exportCameraViewpoint();
    if (!viewpoint) return std::nullopt;
    return toRenderState(*viewpoint);
}

void WindowsReplaySessionAdapter::setExportCameraViewpoint(
    std::optional<keyframe::CameraRenderState> viewpoint
) noexcept {
    std::optional<replay::ReplayCameraViewpoint> converted;
    if (viewpoint) converted = toReplayViewpoint(*viewpoint);
    replay::ReplaySession::getInstance().setExportCameraViewpoint(converted);
}

void WindowsReplaySessionAdapter::updateExportObserver(keyframe::CameraRenderState const& viewpoint) {
    replay::ReplaySession::getInstance().updateExportObserver(toReplayViewpoint(viewpoint));
}

void WindowsReplaySessionAdapter::setExportCompatCamera(
    state::editing::model::CameraKeyframeMode mode,
    std::optional<std::string>                subject
) {
    replay::ReplaySession::getInstance().setExportCompatCamera(mode, std::move(subject));
}

bool WindowsReplaySessionAdapter::beginExportTimeline(int startTick) {
    return replay::ReplaySession::getInstance().beginExportTimeline(startTick);
}

bool WindowsReplaySessionAdapter::beginExportCutSeek(int targetTick, bool forceSnapshot) {
    return replay::ReplaySession::getInstance().beginExportCutSeek(targetTick, forceSnapshot);
}

ports::ReplayExportTickState WindowsReplaySessionAdapter::prepareExportTick(int targetTick) {
    return replay::ReplaySession::getInstance().prepareExportTick(targetTick);
}

bool WindowsReplaySessionAdapter::finishExportTimelineInitialization() {
    return replay::ReplaySession::getInstance().finishExportTimelineInitialization();
}

void WindowsReplaySessionAdapter::endExportTimeline() { replay::ReplaySession::getInstance().endExportTimeline(); }

bool WindowsReplaySessionAdapter::isDimensionTransitionPending() const noexcept {
    return replay::ReplaySession::getInstance().isDimensionTransitionPending();
}

bool WindowsReplaySessionAdapter::isReadyForExport() const {
    return replay::ReplaySession::getInstance().isReadyForExport();
}

void WindowsReplaySessionAdapter::setPreviewClipMuted(bool muted) noexcept { audio::preview::setClipMuted(muted); }

float WindowsReplaySessionAdapter::previewAudioVolume() const noexcept { return audio::preview::volume(); }

bool WindowsReplaySessionAdapter::isPreviewAudioMuted() const noexcept { return audio::preview::isMuted(); }

void WindowsReplaySessionAdapter::updateExternalAudioPreview(
    state::editing::model::EditorStateExt const& project,
    long double                                  replayTick,
    bool                                         playing,
    bool                                         seeking,
    bool                                         exporting,
    float                                        masterVolume,
    bool                                         masterMuted
) {
    audio::external::updatePreview(project, replayTick, playing, seeking, exporting, masterVolume, masterMuted);
}

void WindowsReplaySessionAdapter::stopExternalAudioPreview() { audio::external::stopPreview(); }

void WindowsReplaySessionAdapter::saveLayoutPreferences() { state::saveEditorLayoutPreferences(); }

} // namespace playback::platform::windows
