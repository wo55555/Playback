#pragma once

#include "playback/exporting/ExportCoordinator.h"
#include "playback/exporting/ExportDriverPlatformPort.h"
#include "playback/exporting/ExportKeyframeApplier.h"

#include <functional>
#include <memory>

namespace playback::ports {
class IReplaySession;
}

namespace playback::exporting {

class ReplayExportDriver;

// Platform-neutral front end for the shared export driver. Both Android and a later PC adapter build one of
// these instead of owning the coordinator and the driver themselves.
//
// Lifetime: `session` is a non-owning reference and must outlive this service. ReplayEngine holds the service as
// a non-owning pointer set by the platform; the platform destroys the service first, or calls
// ReplayEngine::attachExportService(nullptr) before destroying it. Destroying the engine while a service still
// references it is undefined.
struct ReplayExportServiceOptions {
    // Encoder (or other writer) availability. PNG sequences are always available and never consult this.
    // Android passes a probe that accepts PNG only; the PC adapter would pass encoder availability.
    std::function<bool(ExportFormat const&)> isFormatAvailable;
    // False keeps every start rejected and isExportAvailable() false even when the renderer is up.
    bool exportAvailable{true};
};

class ReplayExportService {
public:
    ReplayExportService(
        ports::IReplaySession&     session,
        ExportCoordinatorPorts     coordinatorPorts,
        ExportDriverPlatformPort   driverPlatform,
        ExportKeyframePorts        keyframePorts,
        ReplayExportServiceOptions options
    );
    ~ReplayExportService();

    ReplayExportService(ReplayExportService const&)            = delete;
    ReplayExportService& operator=(ReplayExportService const&) = delete;

    [[nodiscard]] bool         isExportAvailable() const;
    [[nodiscard]] bool         isExportFormatAvailable(ExportFormat format) const;
    [[nodiscard]] bool         isExportActive() const;
    [[nodiscard]] ExportStatus exportStatus() const;
    void                       setExportRendererAvailable(bool available);
    [[nodiscard]] bool         startExport(
                ExportSettings                               settings,
                state::editing::model::EditorStateExt const& project,
                std::optional<std::string>                   cameraFallback = std::nullopt
            );
    void               failExport(ExportError error, std::string message);
    void               cancelExport();
    [[nodiscard]] bool pauseExport();
    [[nodiscard]] bool resumeExport();
    void               resetExport();
    void               tickExportBeforeClientUpdate();
    void               tickExportDuringGraphics();
    void               tickExport();

private:
    ports::IReplaySession&              mSession;
    ReplayExportServiceOptions          mOptions;
    ExportCoordinator                   mCoordinator;
    std::unique_ptr<ReplayExportDriver> mDriver;
};

} // namespace playback::exporting
