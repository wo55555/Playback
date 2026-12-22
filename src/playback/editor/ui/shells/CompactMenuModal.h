#pragma once

#include <cstdint>

namespace playback::editor::ui {

struct EditorFrameContext;
struct EditorShellPanels;

class CompactMenuModal {
public:
    void draw(EditorShellPanels& panels, EditorFrameContext const& ctx, bool* escapeConsumed = nullptr);
    void openKeyframeInspector(EditorFrameContext const& ctx);
    void resetSubpage() noexcept;

private:
    enum class Subpage : uint8_t { Root, CameraProps, World, Speed, KeyframeParams };
    Subpage mSubpage{Subpage::Root};
};

} // namespace playback::editor::ui
