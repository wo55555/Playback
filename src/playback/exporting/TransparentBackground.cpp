#include "TransparentBackground.h"

#include "EncoderCatalog.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

namespace playback::exporting {

TransparentBackgroundBlock
queryTransparentBackground(ExportSettings const& settings, std::optional<bool> rendererSupportedOverride) noexcept {
    auto const blocker         = visuals::getReplaySolidSkyBlocker();
    bool const vanillaRenderer = rendererSupportedOverride ? *rendererSupportedOverride
                                                           : (blocker != visuals::ReplaySkyInactiveReason::Renderer);
    return transparentBackgroundBlock({
        vanillaRenderer,
        blocker != visuals::ReplaySkyInactiveReason::Dimension
            && blocker != visuals::ReplaySkyInactiveReason::UnderLiquid,
        supportsAlpha(settings.container, settings.videoCodec),
    });
}

} // namespace playback::exporting
