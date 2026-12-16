#include "playback/exporting/ReplayExportService.h"

#include "playback/exporting/ReplayExportDriver.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"

#include <utility>

namespace playback::exporting {

ReplayExportService::ReplayExportService(
    ports::IReplaySession&     session,
    ExportCoordinatorPorts     coordinatorPorts,
    ExportDriverPlatformPort   driverPlatform,
    ExportKeyframePorts        keyframePorts,
    ReplayExportServiceOptions options
)
: mSession(session),
  mOptions(std::move(options)),
  mCoordinator(std::move(coordinatorPorts)),
  mDriver(
      std::make_unique<ReplayExportDriver>(mCoordinator, mSession, std::move(driverPlatform), std::move(keyframePorts))
  ) {}

ReplayExportService::~ReplayExportService() = default;

bool ReplayExportService::isExportAvailable() const {
    return mOptions.exportAvailable && mDriver && mDriver->isAvailable();
}

bool ReplayExportService::isExportFormatAvailable(ExportFormat format) const {
    if (format == ExportFormat::PngSequence) return true;
    return mOptions.isFormatAvailable && mOptions.isFormatAvailable(format);
}

bool ReplayExportService::isExportActive() const { return mDriver && mDriver->isActive(); }

ExportStatus ReplayExportService::exportStatus() const { return mCoordinator.status(); }

void ReplayExportService::setExportRendererAvailable(bool available) {
    if (mDriver) mDriver->setRendererAvailable(available);
}

bool ReplayExportService::startExport(
    ExportSettings                               settings,
    state::editing::model::EditorStateExt const& project,
    std::optional<std::string>                   cameraFallback
) {
    if (isExportActive()) return false;
    // Only a fixed interval suppresses game audio. A keyframed track overrides the preset's interval.
    bool const gameAudio = settings.audio && (!settings.timelapse || keyframe::hasActiveTimelapseTrack(project));
    if (gameAudio && (!mOptions.exportAvailable || !mDriver || !mDriver->isGameAudioCaptureAvailable())) {
        mCoordinator.fail(ExportError::CaptureUnavailable, "Game audio capture is unavailable for this export");
        return false;
    }
    if (!isExportAvailable()) {
        mCoordinator.fail(ExportError::CaptureUnavailable, "The offline renderer or render clock is unavailable");
        return false;
    }
    // The coordinator treats a PNG sequence as always available, so a platform that cannot write one (or any other
    // format its probe rejects) is stopped here, before the driver installs its clock or pauses the replay.
    if (!isExportFormatAvailable(exportFormatForContainer(settings.container))) {
        if (gameAudio) mCoordinator.fail(ExportError::CaptureUnavailable, "The selected export format is unavailable");
        return false;
    }
    return mDriver->start(std::move(settings), project, std::move(cameraFallback));
}

void ReplayExportService::failExport(ExportError error, std::string message) {
    mCoordinator.fail(error, std::move(message));
}

void ReplayExportService::cancelExport() {
    if (mDriver) mDriver->cancel();
}

bool ReplayExportService::pauseExport() { return mDriver && mDriver->pause(); }

bool ReplayExportService::resumeExport() { return mDriver && mDriver->resume(); }

void ReplayExportService::resetExport() {
    if (mDriver) mDriver->reset();
    else mCoordinator.reset();
}

void ReplayExportService::tickExportBeforeClientUpdate() { tickExport(); }

void ReplayExportService::tickExportDuringGraphics() { tickExport(); }

void ReplayExportService::tickExport() {
    if (mDriver) mDriver->tick();
}

} // namespace playback::exporting
