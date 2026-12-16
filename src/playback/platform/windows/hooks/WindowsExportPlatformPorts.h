#pragma once

#include "playback/exporting/ExportDriverPlatformPort.h"
#include "playback/exporting/OfflineRenderPlatformPort.h"

namespace playback::exporting {

[[nodiscard]] ExportDriverPlatformPort  makeWindowsExportDriverPlatformPort();
[[nodiscard]] OfflineRenderPlatformPort makeWindowsOfflineRenderPlatformPort(visuals::IExportFrameCapture& capture);

} // namespace playback::exporting
