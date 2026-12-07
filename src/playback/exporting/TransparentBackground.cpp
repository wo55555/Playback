#include "TransparentBackground.h"

#include "EncoderCatalog.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

namespace playback::exporting {

char const* transparentBackgroundBlockMessage(TransparentBackgroundBlock block) noexcept {
    switch (block) {
    case TransparentBackgroundBlock::Renderer:
        return "Transparent background needs the vanilla renderer; turn off Vibrant Visuals and ray tracing";
    case TransparentBackgroundBlock::SkyInactive:
        return "Transparent background only works in the Overworld with the camera out of water and lava";
    case TransparentBackgroundBlock::FormatWithoutAlpha:
        return "The selected format cannot store transparency; use PNG, ProRes 4444 or VP9 WebM";
    case TransparentBackgroundBlock::None:
        break;
    }
    return "";
}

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
