#pragma once

#include "playback/configuration/Config.h"

namespace playback::screen {

void hookRecordControls(bool enable);

// Where the recording indicator appears on the HUD while a recording is active.
void                                                    setRecordingIndicatorPosition(configuration::RecordingIndicatorPosition position);
[[nodiscard]] configuration::RecordingIndicatorPosition recordingIndicatorPosition();

// Convenience toggle preserving the last visible corner when re-enabled.
void               setRecordingIndicatorEnabled(bool enabled);
[[nodiscard]] bool isRecordingIndicatorEnabled();

} // namespace playback::screen
