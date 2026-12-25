#pragma once

#include "playback/editor/ui/components/Splitter.h"

namespace playback::editor::ui {

class EditorMenuBar;
class ViewportPanel;
class DetailsPanel;
class TimelinePanel;
class StatusPanel;

struct EditorShellPanels {
    EditorMenuBar& menuBar;
    Splitter&      splitter;
    ViewportPanel& viewport;
    DetailsPanel&  details;
    TimelinePanel& timeline;
    StatusPanel&   status;
    Rect&          shellOverlayRect;
};

} // namespace playback::editor::ui
