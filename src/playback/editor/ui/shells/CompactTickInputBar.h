#pragma once

#include "playback/editor/ui/EditorFrameContext.h"

#include <string>

namespace playback::editor::ui {

class CompactTickInputBar {
public:
    // Draws the 64px helper bar docked directly above the system IME (fallback 288*s when imeHeightPx <= 0).
    // Returns the top Y coordinate of the helper bar in display pixels.
    float draw(EditorFrameContext const& ctx, float imeHeightPx, bool* escapeConsumed = nullptr);

private:
    bool        mWasOpen{false};
    int         mLastPreviewTick{-1};
    std::string mEditBuf;
};

} // namespace playback::editor::ui
