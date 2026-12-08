#pragma once

namespace playback::state::recording {
class RecordingViewModel;
}

namespace playback::screen {

// Render thread, inside an ImGui frame.
void drawRecordingDialogs(state::recording::RecordingViewModel& vm);

} // namespace playback::screen
