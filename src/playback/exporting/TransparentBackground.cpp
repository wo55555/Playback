#include "TransparentBackground.h"

#include "EncoderCatalog.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

namespace playback::exporting {

TransparentBackgroundBlock queryTransparentBackground(ExportSettings const& settings) noexcept {
    auto const blocker = visuals::getReplaySolidSkyBlocker();
    return transparentBackgroundBlock({
        blocker != visuals::ReplaySkyInactiveReason::Renderer,
        blocker != visuals::ReplaySkyInactiveReason::Dimension
            && blocker != visuals::ReplaySkyInactiveReason::UnderLiquid,
        supportsAlpha(settings.container, settings.videoCodec),
    });
}

} // namespace playback::exporting
