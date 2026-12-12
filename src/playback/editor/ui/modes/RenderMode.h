#pragma once

#include "playback/editor/ui/PanelContext.h"
#include "playback/exporting/ExportPauseClock.h"

#include <chrono>
#include <cstdint>

namespace playback::editor::ui {

class RenderMode {
public:
    // Called on entering render mode so each export measures its own elapsed time and speed.
    void reset();
    void draw(PanelContext const& ctx);

private:
    using Clock = std::chrono::steady_clock;

    exporting::ExportPauseClock mClock{Clock::now()};
    // Unpaused time already spent when the first frame arrived.
    Clock::duration mFirstFrameActive{};
    uint64_t        mFirstFrameCount{};
    bool            mHasFirstFrame{false};
    uint32_t        mLastBatchIndex{0};
};

} // namespace playback::editor::ui
