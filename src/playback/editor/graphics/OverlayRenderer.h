#pragma once

#include "playback/visuals/ReplayThumbnail.h"

#include <filesystem>

namespace playback::state {
class EditorContext;
} // namespace playback::state

namespace playback::editor::graphics {

class IOverlayRenderer : public visuals::ReplayThumbnailCaptureProvider {
public:
    ~IOverlayRenderer() override = default;

    virtual void                setContext(state::EditorContext* context)                        = 0;
    [[nodiscard]] virtual void* acquireReplayThumbnailTexture(std::filesystem::path const& path) = 0;
};

[[nodiscard]] IOverlayRenderer& overlayRenderer();

} // namespace playback::editor::graphics
