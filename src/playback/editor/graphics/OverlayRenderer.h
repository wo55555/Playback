#pragma once

#include "playback/visuals/ReplayThumbnail.h"

#include <filesystem>

namespace playback::state {
class EditorContext;
namespace browser {
class ReplayBrowserViewModel;
} // namespace browser
namespace editor {
class EditorViewModel;
} // namespace editor
namespace recording {
class RecordingViewModel;
} // namespace recording
} // namespace playback::state

namespace playback::editor::graphics {

class IOverlayRenderer : public visuals::ReplayThumbnailCaptureProvider {
public:
    ~IOverlayRenderer() override = default;

    virtual void setContext(state::EditorContext* context) = 0;
    virtual void setViewModels(
        state::browser::ReplayBrowserViewModel* browserVm,
        state::recording::RecordingViewModel*   recordingVm,
        state::editor::EditorViewModel*         editorVm = nullptr
    ) {
        (void)browserVm;
        (void)recordingVm;
        (void)editorVm;
    }
    [[nodiscard]] virtual void* acquireReplayThumbnailTexture(std::filesystem::path const& path) = 0;
};

[[nodiscard]] IOverlayRenderer& overlayRenderer();

} // namespace playback::editor::graphics
